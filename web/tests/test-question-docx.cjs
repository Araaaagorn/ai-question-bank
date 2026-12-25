/* DOCX 读取回归。用小型内存 ZIP 验证真实边界、CRC、解压及分题，替身只提供 XML 遍历。 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const zlib = require('node:zlib');
const { Duplex } = require('node:stream');

const ns = 'http://schemas.openxmlformats.org/wordprocessingml/2006/main';
const xmlBody = '<w:document xmlns:w="' + ns + '"><w:body>' +
  ['1. 选出偶数', 'A. 3   B. 4', '答案：B', '2. 计算加法', '答案：4']
    .map(line => '<w:p><w:r><w:t>' + line + '</w:t></w:r></w:p>').join('') + '</w:body></w:document>';

class TestParser {
  parseFromString(xml, type) {
    assert.equal(type, 'application/xml');
    assert.equal(xml, xmlBody);
    const items = Array.from(xml.matchAll(/<w:p>|<w:t>(.+?)<\/w:t>/g), m => ({
      localName: m[1] ? 't' : 'p', namespaceURI: ns, textContent: m[1]
    }));
    return {
      documentElement: { localName: 'document', namespaceURI: ns },
      getElementsByTagName: () => [], getElementsByTagNameNS: () => [{}],
      createTreeWalker: () => ({ nextNode: () => items.shift() })
    };
  }
}

// 旧版 Node 缺少 deflate-raw 的标准类型，用同一算法的 zlib 流。
class Inflate {
  constructor(method) {
    assert.equal(method, 'deflate-raw');
    return Duplex.toWeb(zlib.createInflateRaw());
  }
}

const source = fs.readFileSync(path.join(__dirname, '..', 'js', 'question-docx.js'), 'utf8');
const docx = vm.runInNewContext(source + '; QuestionDocx', {
  TextEncoder, TextDecoder, Blob, DecompressionStream: Inflate, DOMParser: TestParser
});

function file({ name = 'word/document.xml', body = xmlBody, method = 8,
                flags = 0, corrupt = false, size } = {}) {
  const xml = Buffer.from(body);
  const data = method ? zlib.deflateRawSync(xml) : xml;
  let crc = 0xffffffff;
  for (const byte of xml) {
    crc ^= byte;
    for (let i = 0; i < 8; i++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
  }
  const local = Buffer.alloc(30 + name.length);
  local.writeUInt32LE(0x04034b50);
  local.writeUInt16LE(flags, 6);
  local.writeUInt16LE(method, 8);
  local.writeUInt32LE(corrupt ? 0 : ~crc >>> 0, 14);
  local.writeUInt32LE(data.length, 18);
  local.writeUInt32LE(size ?? xml.length, 22);
  local.writeUInt16LE(name.length, 26);
  local.write(name, 30);
  const central = Buffer.alloc(46 + name.length);
  central.writeUInt32LE(0x02014b50);
  local.copy(central, 6, 4, 30);
  central.write(name, 46);
  const end = Buffer.alloc(22);
  end.writeUInt32LE(0x06054b50);
  end.writeUInt16LE(1, 8);
  end.writeUInt16LE(1, 10);
  end.writeUInt32LE(central.length, 12);
  end.writeUInt32LE(local.length + data.length, 16);
  return new Blob([local, data, central, end]);
}

(async () => {
  for (const method of [0, 8]) {
    assert.equal(await docx.read(file({ method })),
      '## 1. 选出偶数\nA. 3\nB. 4\n答案：B\n\n## 2. 计算加法\n答案：4');
  }
  for (const invalid of [{ flags: 1 }, { method: 12 }, { corrupt: true },
    { name: '../word/document.xml' }, { size: 4 }, { size: 9 * 1024 * 1024 },
    { body: '<!DOCTYPE xml>' + xmlBody }]) {
    await assert.rejects(docx.read(file(invalid)), /Word|正文/);
  }
  await assert.rejects(docx.read(new Blob(['not a word file'])), /Word/);
  await assert.rejects(docx.read({ size: 21 * 1024 * 1024 }), /20 MiB/);
  console.log('PASS Word 本地解析，压缩、校验、损坏、加密、超限与非法正文');
})().catch(error => { console.error(error); process.exitCode = 1; });
