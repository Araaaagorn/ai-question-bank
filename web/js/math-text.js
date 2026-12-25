/* Render only delimited math. User input outside formulas always stays in text nodes.
 * KaTeX 0.19.1 (MIT, web/vendor/katex/LICENSE), MathML mode needs no remote fonts. */
function renderMathText(element, text) {
  if (typeof katex === 'undefined' || !text || text.length > 65536) return;
  const parts = /\\\(([\s\S]*?)\\\)|\\\[([\s\S]*?)\\\]|\$\$([\s\S]*?)\$\$|\$([^\n$]+)\$|\*\*([^*\n]+)\*\*/g;
  const nodes = document.createDocumentFragment();
  let offset = 0, count = 0;
  for (const match of text.matchAll(parts)) {
    if (++count > 96) break;
    nodes.append(text.slice(offset, match.index));
    const node = document.createElement(match[5] ? 'strong' : 'span');
    if (match[5]) node.textContent = match[5];
    else {
      const tex = match[1] ?? match[2] ?? match[3] ?? match[4];
      try {
        if (!tex || tex.length > 2048) throw new Error('math length');
        katex.render(tex, node, {
          output: 'mathml', displayMode: !!(match[2] || match[3]), trust: false,
          throwOnError: true, strict: 'error', maxSize: 10, maxExpand: 300
        });
      } catch (_) {
        node.textContent = match[0];
      }
    }
    nodes.append(node);
    offset = match.index + match[0].length;
  }
  if (offset) {
    nodes.append(text.slice(offset));
    element.replaceChildren(nodes);
  }
}
