/* 批量导入始终走真实服务，只允许确认与上次预览完全相同的原文。 */
const QuestionImport = (() => {
  const sample = `## 正方形的边长是 6 厘米，面积是多少平方厘米？
A. 24
B. 36
C. 48
答案：B
解析：面积等于边长的平方，6 × 6 = 36。
知识点：平面几何，面积
标签：基础
难度：1

## 等差数列的首项为 3，公差为 2，求第 10 项。
答案：21
解析：3 + (10 − 1) × 2 = 21。
知识点：等差数列
标签：基础
难度：2`;

  function describe(entry) {
    if (entry.status !== 'ok') {
      return `<li class="qb-failed">第 ${entry.index} 题 · ${escapeHtml(entry.reason || '校验失败')}</li>`;
    }
    const q = entry.question;
    const details = (q.options || []).map(o => o.label + '. ' + o.text);
    details.push('答案　' + q.answer);
    if (q.analysis) details.push('解析　' + q.analysis);
    const labels = [...(q.knowledge_points || []), ...(q.tags || []).map(t => '#' + t)];
    if (q.difficulty) labels.push('难度 ' + q.difficulty);
    if (labels.length) details.push(labels.join(' · '));
    return `<li><strong>第 ${entry.index} 题 · ${escapeHtml(q.content)}</strong>
      <p>${escapeHtml(details.join('\n'))}</p></li>`;
  }

  function open(onImported) {
    const token = API.getToken();
    if (!token || !['teacher', 'admin'].includes(API.getUser()?.role)) return;
    const dialog = document.createElement('dialog');
    dialog.id = 'qImportDialog';
    dialog.setAttribute('aria-labelledby', 'qImportTitle');
    dialog.innerHTML = `
      <div class="qb-row qb-between">
        <h3 id="qImportTitle">批量导入</h3>
        <button id="qImportClose" class="btn btn-secondary btn-sm">关闭</button>
      </div>
      <p>每题独占一个标题或用空行分题。答案单独一行，每次最多导入 500 题。</p>
      <div class="qb-row">
        <select id="qImportFormat" aria-label="输入格式">
          <option value="markdown">Markdown</option>
          <option value="text">纯文本</option>
          <option value="latex">LaTeX</option>
        </select>
        <input id="qImportFile" type="file" accept=".md,.markdown,.txt,.tex,.latex,.docx" aria-label="选择 Word 或 UTF-8 文本">
        <button class="btn btn-secondary btn-sm" id="qImportSample">填入示例</button>
      </div>
      <details><summary>如何导入 Word、PDF、图片和 LaTeX？</summary>
        .docx 可直接选择，浏览器在本机读取正文并转成 Markdown。请检查题号、公式和答案。
        在项目根目录运行 <code>python3 scripts/extract_questions.py 试卷.pdf -o 草稿.md</code>，
        将路径换成你的 .pdf、.png 或 .jpg，再选择生成的 .md 文件。OCR 结果请逐题核对。
        LaTeX 每题用独占一行的 <code>\\begin{question}</code> 与 <code>\\end{question}</code> 包围，答案沿用「答案：…」。
      </details>
      <div class="qb-columns">
        <textarea id="qImportText" aria-label="题目原文" placeholder="## 第一题&#10;A. 选项一&#10;B. 选项二&#10;答案：B" spellcheck="false"></textarea>
        <ol id="qImportResults" aria-label="逐题预览"></ol>
      </div>
      <p id="qImportStatus" role="status"></p>
      <div class="qb-row">
        <button id="qImportPreview" class="btn btn-secondary">预览校验</button>
        <button id="qImportConfirm" class="btn btn-primary" disabled>确认导入</button>
      </div>`;
    const el = id => dialog.querySelector('#qImport' + id);
    const input = el('Text'), format = el('Format'), results = el('Results'), status = el('Status');
    let approved = null, busy = false;
    const active = () => dialog.open && token === API.getToken() &&
      !document.getElementById('page-questions').classList.contains('hidden');
    function setBusy(value) {
      busy = value;
      for (const name of ['Text', 'Format', 'Sample', 'File', 'Preview', 'Close']) el(name).disabled = busy;
      el('Confirm').disabled = busy || !approved;
    }
    function invalidate() {
      approved = null;
      results.innerHTML = '';
      status.textContent = '预览不会写入题库，请核对题干、选项和答案。';
      el('Confirm').disabled = true;
      el('Confirm').textContent = '确认导入';
    }
    function close() {
      window.removeEventListener('hashchange', close);
      dialog.close();
      dialog.remove();
    }

    async function submit(preview) {
      if (busy || !active()) return;
      const current = { format: format.value, text: input.value };
      if (!preview && (!approved || approved.text !== current.text || approved.format !== current.format)) {
        invalidate();
        return;
      }
      if (preview) invalidate();
      if (!current.text.trim()) {
        status.textContent = '请先填入题目。';
        return;
      }
      if (new TextEncoder().encode(JSON.stringify({ ...current, dry_run: false })).length > 65536) {
        status.textContent = '请求超过 64 KiB，请分成多批导入。';
        return;
      }
      setBusy(true);
      status.textContent = preview ? '校验中…' : '正在写入题库，请勿重复提交。';
      try {
        const data = await API.importQuestions({ ...current, dry_run: preview });
        if (!active()) return;
        if (!Array.isArray(data.results) || !Number.isSafeInteger(data.imported) ||
            !data.results.every((result, i) => result.index === i + 1 &&
              (result.status === 'ok' || result.status === 'error')) ||
            !Number.isSafeInteger(data.failed) || data.results.length !== data.imported + data.failed ||
            !!data.dry_run !== preview) throw new Error('服务返回结果不完整。');
        if (preview) {
          results.innerHTML = data.results.map(describe).join('');
          status.textContent = `可导入 ${data.imported} 题，失败 ${data.failed} 题。` +
            (data.failed ? '请修改原文后重新预览，或仅导入通过项。' : '请核对内容后确认。');
          if (data.imported > 0) approved = current;
          el('Confirm').textContent = `确认导入 ${data.imported} 题`;
        } else {
          const ids = data.results.filter(e => e.status === 'ok').map(e => e.question_id);
          const errors = data.results.filter(e => e.status === 'error').map(e => e.index);
          const summary = `已导入 ${data.imported} 题，题号 ${ids.slice(0, 12).join('、')}${ids.length > 12 ? '…' : ''}` +
            (errors.length ? `。第 ${errors.join('、')} 题未导入，请单独修正后重试。` : '。');
          close();
          onImported(summary);
        }
      } catch (e) {
        if (!active()) return;
        invalidate();
        status.textContent = (preview ? '预览失败。' : '导入未确认，请先核对题库，再决定是否重试。') + e.message;
      } finally {
        if (active()) setBusy(false);
      }
    }

    dialog.oncancel = event => { event.preventDefault(); if (!busy) close(); };
    el('Close').onclick = close;
    input.oninput = format.onchange = () => { el('File').value = ''; invalidate(); };
    el('Preview').onclick = () => submit(true);
    el('Confirm').onclick = () => submit(false);
    el('Sample').onclick = () => {
      if (input.value.trim() && !confirm('用示例替换当前原文？')) return;
      format.value = 'markdown';
      input.value = sample;
      el('File').value = '';
      invalidate();
    };
    el('File').onchange = async event => {
      const file = event.target.files[0];
      if (!file || busy || !active()) return;
      invalidate();
      setBusy(true);
      try {
        const extension = file.name.split('.').pop().toLowerCase();
        const word = extension === 'docx';
        if (!word && file.size > 65536) throw new Error('文件超过 64 KiB，请分批导入。');
        const kind = { md: 'markdown', markdown: 'markdown', docx: 'markdown',
          txt: 'text', tex: 'latex', latex: 'latex' }[extension];
        if (typeof kind !== 'string') throw new Error('请先将文档或图片转换为 Markdown。');
        const text = word ? await QuestionDocx.read(file) :
          new TextDecoder('utf-8', { fatal: true }).decode(await file.arrayBuffer());
        if (!active()) return;
        if (input.value.trim() && !confirm('用文件替换当前原文？')) {
          event.target.value = '';
          return;
        }
        if (text.includes('\0')) throw new Error('文件包含二进制数据，请另存为 UTF-8 文本。');
        input.value = text;
        format.value = kind;
        if (word) status.textContent = '已在本机读取 Word 正文，请核对分题、公式和答案后预览。';
      } catch (e) {
        event.target.value = '';
        if (active()) status.textContent = '读取文件失败。' + e.message;
      } finally {
        if (active()) setBusy(false);
      }
    };
    invalidate();
    document.getElementById('questionsList').appendChild(dialog);
    window.addEventListener('hashchange', close);
    dialog.showModal();
    input.focus();
  }
  return { open };
})();
