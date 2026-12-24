/* 在浏览器内读取 DOCX 正文。只读一个 ZIP 条目，不展开文件树、不加载关系或外链。
 * 页面只使用校对后的字符串，原始 XML 和文档不会交给服务器。 */
const QuestionDocx = (() => {
  const maxFile = 20 * 1024 * 1024;
  const maxXml = 8 * 1024 * 1024;
  const invalid = () => { throw new Error('Word 文件已损坏或格式不支持，请另存为标准 .docx。'); };

  function documentEntry(bytes) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const u16 = at => view.getUint16(at, true);
    const u32 = at => view.getUint32(at, true);
    // EOCD 后允许最长 65535 字节注释。拒绝跨卷和 ZIP64。
    let end = bytes.length - 22;
    const min = Math.max(0, end - 65535);
    while (end >= min && (u32(end) !== 0x06054b50 || end + 22 + u16(end + 20) !== bytes.length)) end--;
    if (end < min || u32(end + 4) || u16(end + 8) !== u16(end + 10)) invalid();
    const count = u16(end + 10), central = u32(end + 16);
    if (count > 4096 || central + u32(end + 12) !== end) invalid();
    const name = new TextEncoder().encode('word/document.xml');
    const isBody = (offset, size) => size === name.length &&
      name.every((byte, i) => bytes[offset + i] === byte);
    let pos = central, entry;
    for (let i = 0; i < count; i++) {
      if (pos + 46 > end || u32(pos) !== 0x02014b50) invalid();
      const len = u16(pos + 28);
      const next = pos + 46 + len + u16(pos + 30) + u16(pos + 32);
      if (next > end) invalid();
      if (isBody(pos + 46, len)) {
        const method = u16(pos + 10), size = u32(pos + 24), packed = u32(pos + 20);
        const local = u32(pos + 42);
        if (size > maxXml) throw new Error('Word 正文超过 8 MiB，请拆成多个文件。');
        if (entry || !size || !packed || u16(pos + 34) || (u16(pos + 8) & 1) ||
            ![0, 8].includes(method) || local + 30 > central || u32(local) !== 0x04034b50 ||
            u16(local + 6) !== u16(pos + 8) || u16(local + 8) !== method ||
            !isBody(local + 30, u16(local + 26))) invalid();
        const offset = local + 30 + len + u16(local + 28);
        if (offset + packed > central) invalid();
        entry = { method, size, packed: bytes.subarray(offset, offset + packed), crc: u32(pos + 16) };
      }
      pos = next;
    }
    if (pos !== end || !entry) invalid();
    return entry;
  }

  async function unpack(entry) {
    let bytes = entry.packed;
    if (entry.method === 8) {
      let decoder;
      try { decoder = new DecompressionStream('deflate-raw'); }
      catch { throw new Error('此浏览器无法读取压缩文档，请升级浏览器或使用本地提取脚本。'); }
      const reader = new Blob([bytes]).stream().pipeThrough(decoder).getReader();
      bytes = new Uint8Array(entry.size);
      let written = 0;
      try {
        while (true) {
          const { done, value } = await reader.read();
          if (done) break;
          if (written + value.length > entry.size) {
            await reader.cancel();
            invalid();
          }
          bytes.set(value, written);
          written += value.length;
        }
      } catch { invalid(); }
      if (written !== entry.size) invalid();
    }
    if (bytes.length !== entry.size) invalid();
    let crc = 0xffffffff;
    for (const byte of bytes) {
      crc ^= byte;
      for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
    }
    if ((~crc >>> 0) !== entry.crc) invalid();
    return bytes;
  }

  function paragraphs(xml) {
    if (/<!DOCTYPE|<!ENTITY|<\?xml-stylesheet/i.test(xml)) invalid();
    const doc = new DOMParser().parseFromString(xml, 'application/xml');
    const ns = doc.documentElement.namespaceURI;
    if (doc.documentElement.localName !== 'document' ||
        !['http://schemas.openxmlformats.org/wordprocessingml/2006/main',
          'http://purl.oclc.org/ooxml/wordprocessingml/main'].includes(ns) ||
        doc.getElementsByTagName('parsererror').length) invalid();
    const body = doc.getElementsByTagNameNS(ns, 'body')[0];
    if (!body) invalid();
    const walker = doc.createTreeWalker(body, 1); // NodeFilter.SHOW_ELEMENT
    const parts = [];
    for (let node = walker.nextNode(); node; node = walker.nextNode()) {
      if (node.namespaceURI !== ns) continue;
      if (['p', 'br', 'cr'].includes(node.localName)) parts.push('\n');
      else if (node.localName === 'tab') parts.push(' ');
      else if (node.localName === 't' && !node.childElementCount) parts.push(node.textContent);
    }
    return parts.join('');
  }

  function markdown(text) {
    const lines = [];
    let answered = false;
    for (let line of text.split(/\r?\n/)) {
      line = line.trim();
      if (!line) continue;
      const marker = /^(?:【(?:答案|知识点|解析|难度|标签)】|(?:答案|知识点|解析|难度|标签)\s*[:：])/.test(line);
      const numbered = /^(?:第\s*\d+\s*题[：:]?|\d+\s*[.、．](?!\d)|#{1,6}\s+)/.test(line);
      if (!lines.length || numbered || (answered && !marker)) {
        if (lines.length) lines.push('');
        line = '## ' + line.replace(/^#{1,6}\s+/, '');
        answered = false;
      }
      if (/^(?:【答案】|答案\s*[:：])/.test(line)) answered = true;
      lines.push(marker ? line : line.replace(/\s+(?=[A-Z][.、．:：])/g, '\n'));
    }
    if (!lines.length) throw new Error('Word 正文没有可提取的文字，请改用 OCR 或粘贴题目文本。');
    return lines.join('\n');
  }

  async function read(file) {
    if (!file.size || file.size > maxFile) throw new Error('请选择非空且不超过 20 MiB 的 Word 文件。');
    const entry = documentEntry(new Uint8Array(await file.arrayBuffer()));
    const xml = new TextDecoder('utf-8', { fatal: true }).decode(await unpack(entry));
    return markdown(paragraphs(xml));
  }
  return { read };
})();
