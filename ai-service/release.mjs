// Bundle the single runtime entrypoint, never dist/test or the evaluation CLI.
import { build } from 'esbuild';
import { isBuiltin } from 'node:module';
import { mkdirSync, readFileSync, readdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

process.chdir(import.meta.dirname);
const read = path => readFileSync(path, 'utf8');
const skills = Object.fromEntries(['solve-question', 'give-hints', 'review-answer']
  .map(name => [name, read(join('skills', name, 'SKILL.md'))]));
const dir = 'dist/release';
const entry = dir + '/server.mjs';
const result = await build({
  entryPoints: ['src/server.ts'], outfile: entry,
  write: false, metafile: true, bundle: true, format: 'esm', platform: 'node',
  target: 'node22.19', charset: 'utf8', minify: true, legalComments: 'inline',
  // Some bundled CommonJS libraries import built-ins via require("process").
  banner: { js: "import { createRequire } from 'node:module'; const require = createRequire(import.meta.url);" },
  define: { __AQB_RELEASE__: 'true', __AQB_SKILLS__: JSON.stringify(skills) },
});
const outputs = Object.values(result.metafile.outputs);
if (outputs.length !== 1 || outputs[0].imports.some(dep => !isBuiltin(dep.path))) {
  throw new Error('Release must be a single file with only Node built-in imports');
}
const inputs = Object.keys(outputs[0].inputs);
const code = result.outputFiles[0].text;
if (inputs.some(path => /(^test\/|\/providers\/faux\.|^src\/evaluate\.)/.test(path)) ||
    /question-bank-mock|AI_MOCK_DELAY_MS|mockDelayMs|\/SKILL\.md|接口演示|sourceMappingURL=/.test(code)) {
  throw new Error('Development provider, test data or an external asset remained in the release');
}

// List licenses only for dependencies contributing bytes to this bundle.
const dependencies = new Set();
for (const path of inputs) {
  const root = /^(.+\/)?node_modules\/(?:@[^/]+\/)?[^/]+/.exec(path)?.[0];
  if (root) dependencies.add(root);
}
const notices = [];
for (const root of [...dependencies].sort()) {
  const pkg = JSON.parse(read(join(root, 'package.json')));
  const files = readdirSync(root).filter(name => /^(licen[sc]e|notice)([-.].*)?$/i.test(name));
  const texts = files.map(file => read(join(root, file)).trim());
  // Pi's npm tarballs omit their repository license. Source for v0.84.1
  // https://github.com/earendil-works/pi/blob/53fa77ccd8a279eb87e92294ef3687b03ff80112/LICENSE
  if (!texts.length && pkg.name.startsWith('@earendil-works/pi-') &&
      pkg.license === 'MIT' && pkg.version === '0.84.1') {
    texts.push(read('pi-license.txt').trim());
  }
  if (!texts.length || texts.some(text => !text)) throw new Error('Missing license for ' + pkg.name);
  notices.push([pkg.name + '@' + pkg.version + ' (' + pkg.license + ')', ...texts].join('\n\n'));
}
mkdirSync(dir, { recursive: true });
writeFileSync(dir + '/THIRD-PARTY-NOTICES.txt', notices.join('\n\n' + '='.repeat(72) + '\n\n') + '\n');
writeFileSync(entry, code);
console.log('Built', entry, outputs[0].bytes, 'bytes with', notices.length, 'third-party notices');
