#!/usr/bin/env python3
"""Run the shipped nginx rules: public API works, all internal paths stay private."""
import http.server
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.request

ROOT=Path(__file__).resolve().parents[3]


def port():
    with socket.socket() as s:
        s.bind(('127.0.0.1',0))
        return s.getsockname()[1]


def main():
    binary=os.environ.get('AQB_NGINX_BIN') or shutil.which('nginx')
    if not binary:
        candidate=Path.home()/'.local/share/ai-question-bank/nginx/usr/sbin/nginx'
        if candidate.is_file(): binary=str(candidate)
    if not binary: raise RuntimeError('nginx is required for proxy isolation regression')
    seen=[]
    class Backend(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            seen.append(self.path)
            self.send_response(200); self.end_headers(); self.wfile.write(b'{"status":"ok"}')
        def log_message(self,*_): pass
    backend=http.server.ThreadingHTTPServer(('127.0.0.1',0),Backend)
    thread=threading.Thread(target=backend.serve_forever,daemon=True); thread.start()
    with tempfile.TemporaryDirectory(prefix='aqb-nginx-review-') as directory:
        tmp=Path(directory);web=tmp/'web';(web/'internal').mkdir(parents=True)
        (web/'test.js').write_text('public asset',encoding='utf-8')
        (web/'internal/probe.js').write_text('must never be public',encoding='utf-8')
        public_port=port()
        rules=(ROOT/'deploy/nginx/ai-question-bank.conf').read_text()
        rules=rules.replace('127.0.0.1:8000',f'127.0.0.1:{backend.server_port}')
        rules=rules.replace('listen 80;',f'listen 127.0.0.1:{public_port};')
        rules=rules.replace('/opt/ai-question-bank/web',str(web))
        rules=rules.replace('/etc/nginx/proxy_params_common.conf',str(ROOT/'deploy/nginx/proxy_params_common.conf'))
        config=tmp/'nginx.conf'
        config.write_text(f'worker_processes 1;\npid {tmp}/nginx.pid;\nerror_log {tmp}/error.log;\nevents {{ worker_connections 64; }}\nhttp {{\naccess_log off;\nclient_body_temp_path {tmp}/client;\nproxy_temp_path {tmp}/proxy;\nfastcgi_temp_path {tmp}/fastcgi;\nuwsgi_temp_path {tmp}/uwsgi;\nscgi_temp_path {tmp}/scgi;\n'+rules+'\n}\n',encoding='utf-8')
        # Ubuntu 22.04 ships nginx 1.18, which predates the -e flag.
        command=[binary,'-p',str(tmp),'-c',str(config)]
        usage=subprocess.run([binary,'-h'],capture_output=True,timeout=5)
        if b'-e filename' in usage.stdout+usage.stderr:
            command.extend(['-e',str(tmp/'bootstrap.log')])
        checked=subprocess.run([*command,'-t'],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        assert checked.returncode==0,checked.stderr.decode(errors='replace')
        log=open(tmp/'process.log','wb')
        process=subprocess.Popen([*command,'-g','daemon off;'],stdout=log,stderr=log)
        opener=urllib.request.build_opener(urllib.request.ProxyHandler({}))
        def get(path):
            req=urllib.request.Request(f'http://127.0.0.1:{public_port}'+path,
                headers={'Authorization':'Bearer test-only-service-token-1234567890'})
            try: response=opener.open(req,timeout=2)
            except urllib.error.HTTPError as error: response=error
            with response: return response.status,response.read()
        try:
            for _ in range(100):
                try:
                    if get('/test.js')[0]==200: break
                except OSError: pass
                time.sleep(0.02)
            else: raise AssertionError('nginx did not start')
            assert get('/test.js')==(200,b'public asset')
            assert get('/api/v1/health')[0]==200
            for path in ['/internal','/internal/v1/queue/outbox','/internal/v1/ops/summary',
                         '/internal/probe.js','/%69nternal/v1/queue/outbox','/internal//v1/ops/summary']:
                assert get(path)[0]==404,path
            assert seen==['/api/v1/health'],seen
        finally:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill(); process.wait()
            log.close();backend.shutdown();backend.server_close();thread.join(timeout=3)
    print('PASS: shipped nginx config permits public API/assets and blocks internal paths before proxy/static handling')


if __name__=='__main__': main()
