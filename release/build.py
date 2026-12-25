"""Build an explicit allowlist for a single-host x86-64 Linux distribution."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VERSION = '1.0.0-rc.2'
NAME = f'ai-question-bank-{VERSION}-linux-x86_64'
VIDEOS = ('01-install.mp4', '02-usage.mp4')


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as fp:
        for part in iter(lambda:fp.read(1024 * 256), b''):
            h.update(part)
    return h.hexdigest()


def populate(stage, videos):
    sources = {
        'network_access.py': 'release/network_access.py',
        'bankctl': 'release/bankctl', 'install.sh':'release/install.sh',
        'bin/bank-server':'server/ai-question-bank-release',
        'bin/credential-check':'server/credential-check',
        'LICENSE':'LICENSE',
        'ai-service/server.mjs':'ai-service/dist/release/server.mjs',
        'ai-service/THIRD-PARTY-NOTICES.txt':'ai-service/dist/release/THIRD-PARTY-NOTICES.txt',
        'docs/deployment.md':'release/docs/deployment.md', 'docs/user-guide.md':'release/docs/user-guide.md',
        'web/index.html':'web/index.html', 'web/vendor/katex/LICENSE':'web/vendor/katex/LICENSE'}
    for name in ('ai_backup.py', 'ai_restore.py', 'extract_questions.py',
                 'duplicate_search.py', 'reconcile_usage.py'):
        sources['scripts/'+name] = 'scripts/'+name
    index = (ROOT/'web/index.html').read_text('utf8')
    for file in re.findall(r'(?:src|href)="/((?:js|css|vendor)/[A-Za-z0-9_./-]+\.(?:js|css))"', index):
        if '..' in file:
            raise ValueError(file)
        sources['web/'+file] = 'web/'+file
    if 'web/js/app.js' not in sources or 'web/css/style.css' not in sources:
        raise ValueError('static file list')
    for name, rel in sources.items():
        target = stage/name
        target.parent.mkdir(parents=True, exist_ok=True)
        source = ROOT/rel
        if not source.is_file() or source.resolve() != source:
            raise ValueError(f'找不到正式文件或文件指向外部：{rel}')
        shutil.copyfile(source, target)
        if name.startswith('bin/'):
            subprocess.run(['strip', '--strip-unneeded', target], check=True)
        if name.startswith('bin/') or name in ('bankctl','install.sh'):
            target.chmod(0o755)
    cjson = (ROOT/'server/third_party/cJSON.c').read_text('utf8').split('*/',1)[0]
    (stage/'bin/cJSON-LICENSE.txt').write_text(cjson[2:].strip()+'\n',encoding='utf8')
    if videos:
        for file in VIDEOS:
            path = videos/file
            with path.open('rb') as f:
                if f.read(8)[4:] != b'ftyp' or path.stat().st_size < 10000:
                    raise ValueError('无效的视频文件 '+file)
            shutil.copyfile(path, stage/'docs'/file)
    files = {}
    for p in sorted(stage.rglob('*')):
        if not p.is_file():
            continue
        name = p.relative_to(stage).as_posix()
        if not name.startswith('docs/') and p.suffix not in ('.txt',):
            data = p.read_bytes()
            if any(flag in data for flag in (b'DEMO_ADMIN_PW',b'admin123',b'teacher123',b'student123',
                                              b'db_seed_questions',b'qImportSample',b'AI_MOCK_DELAY_MS')):
                raise ValueError(f'{name} 含开发预置数据或开关')
        files[name] = digest(p)
    meta = dict(product='ai-question-bank', version=VERSION, format=1, target='linux-x86_64',
                files=files)
    (stage/'release.json').write_text(json.dumps(meta, indent=2, sort_keys=True)+'\n', encoding='utf8')


def normalized(entry):
    entry.mtime = 0
    entry.uid = entry.gid = 0
    entry.uname = entry.gname = ''
    entry.mode = 0o755 if entry.isdir() or entry.mode & 0o111 else 0o644
    return entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--videos', type=Path)
    parser.add_argument('--output', type=Path, default=ROOT/'release-output')
    parser.add_argument('--preview', type=Path, help='仅在新目录组装内部验收环境，不发行无视频的归档')
    args = parser.parse_args()
    if platform.system() != 'Linux' or platform.machine() != 'x86_64':
        parser.error('请在目标 Linux x86-64 工具链中构建')
    if args.preview:
        args.preview.mkdir()
        populate(args.preview, None)
        return
    if not args.videos or not all((args.videos/f).is_file() for f in VIDEOS):
        parser.error('缺少发布教学视频 ' + ', '.join(VIDEOS))
    args.output.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        stage = Path(tmp)/NAME
        stage.mkdir()
        populate(stage, args.videos)
        archive = Path(tmp)/(NAME+'.tar.gz')
        with archive.open('wb') as fp, gzip.GzipFile(filename='', fileobj=fp, mode='wb', mtime=0) as gz:
            with tarfile.open(mode='w',fileobj=gz) as tar:
                tar.add(stage, arcname=NAME, filter=normalized)
        check = Path(tmp)/(archive.name+'.sha256')
        check.write_text(digest(archive)+'  '+archive.name+'\n',encoding='ascii')
        archive.replace(args.output/archive.name)
        check.replace(args.output/check.name)
        print(args.output/archive.name)


if __name__ == '__main__':
    main()
