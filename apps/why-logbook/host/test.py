#!/usr/bin/env python3
"""The app on this PC against a real WebDAV server (pip install wsgidav cheroot requests), and its web page.
   host/build.sh && python3 host/test.py"""
import os, re, shutil, subprocess, sys, tempfile, threading, time, zipfile, io
import requests
from cheroot import wsgi
from wsgidav.wsgidav_app import WsgiDAVApp

here = os.path.dirname(os.path.abspath(__file__))
tmp = tempfile.mkdtemp(prefix='logbook-test-')
srv = tmp + '/server'; os.makedirs(srv)
app = WsgiDAVApp({'provider_mapping': {'/': srv}, 'simple_dc': {'user_mapping': {'*': {'me': {'password': 'pa:ss'}}}},
                  'http_authenticator': {'accept_digest': False}, 'verbose': 0, 'logging': {'enable': False}})
web = wsgi.Server(('127.0.0.1', 8098), app); threading.Thread(target=web.safe_start, daemon=True).start(); time.sleep(.5)
base = srv + '/My Logbook'
fails = 0

def check(what, ok, info=''):
    global fails
    fails += not ok
    print(('ok    ' if ok else 'FAIL  ') + what, '' if ok else info)

class Badge:
    def __init__(s, name, **env):
        s.home = f'{tmp}/{name}'; s.n = s.home + '/notes'; os.makedirs(s.home + '/config', exist_ok=True); os.makedirs(s.n, exist_ok=True)
        open(s.home + '/config/settings.txt', 'w').write('dav_url=http://127.0.0.1:8098/My%20Logbook/\ndav_user=me\ndav_pass=pa:ss\n')
        s.env = dict(os.environ, LOGBOOK_HOME=s.home, LOGBOOK_TIME='1786277520', TZ='Europe/Amsterdam', **env)
    def run(s, script):
        r = subprocess.run([here + '/build/logbook-why2025'], input=script, text=True, capture_output=True, env=s.env, timeout=60)
        if r.returncode or 'ERROR' in r.stderr or 'runtime error' in r.stderr: check('runs', False, r.stderr[-3000:])
        return r.stdout
    def sync(s):
        m = re.search(r'sync failed=(\d) sent=(\d+) received=(\d+) conflicts=(\d+) removed=(\d+) ?(.*)', s.run('key cloud\nkey cloud\nwaitsync\nkey cross\nkey cross\n'))
        return tuple(int(x) for x in m.groups()[:5]) + (m[6],)
    def w(s, p, t): os.makedirs(os.path.dirname(f'{s.n}/{p}'), exist_ok=True); open(f'{s.n}/{p}', 'w').write(t)
    def r(s, p):
        try: return open(f'{s.n}/{p}').read()
        except FileNotFoundError: return None
    def rm(s, p): os.remove(f'{s.n}/{p}')
    def ls(s): return sorted(f'{d}/{f}' for d in ('journal', 'notes') for f in os.listdir(f'{s.n}/{d}'))

a, b = Badge('a'), Badge('b')
a.w('journal/2026-08-09.md', '# dag\n'); a.w('notes/Ideeën & "co" #1.md'.replace('"', '').replace('#', ''), 'één\n'); a.w('notes/leeg.md', '')
r = a.sync(); check('first sync sends all, makes the folders', r[:5] == (0, 3, 0, 0, 0), r)
check('on the server', sorted(os.listdir(base + '/notes')) == sorted(['Ideeën & co 1.md', 'leeg.md']), os.listdir(base + '/notes'))
r = a.sync(); check('again: nothing to do', r[:5] == (0, 0, 0, 0, 0), r)
r = b.sync(); check('second badge gets all', r[:5] == (0, 0, 3, 0, 0), r); check('same files', a.ls() == b.ls() and b.r('notes/Ideeën & co 1.md') == 'één\n')
time.sleep(1.1)
b.w('journal/2026-08-09.md', '# dag\nvan b\n'); r = b.sync(); check('b sends a change', r[:5] == (0, 1, 0, 0, 0), r)
r = a.sync(); check('a gets it', r[:5] == (0, 0, 1, 0, 0) and a.r('journal/2026-08-09.md') == '# dag\nvan b\n', r)
time.sleep(1.1)
a.w('journal/2026-08-09.md', 'A\n'); b.w('journal/2026-08-09.md', 'B\n'); a.sync(); r = b.sync()
both = [f for f in b.ls() if 'conflict' in f]
check('both changed: both kept', r[3] == 1 and b.r('journal/2026-08-09.md') == 'A\n' and len(both) == 1 and b.r(both[0]) == 'B\n', (r, b.ls()))
r = a.sync(); check('the kept one reaches a', a.r(both[0]) == 'B\n', (r, a.ls()))
r = b.sync(); check('and then it is quiet', r[:5] == (0, 0, 0, 0, 0), r)
time.sleep(1.1)
a.w('notes/leeg.md', 'zelfde'); b.w('notes/leeg.md', 'zelfde'); a.sync(); r = b.sync(); check('same change on both: no conflict', r[3] == 0 and not r[0], r)
a.rm('notes/leeg.md'); a.sync(); r = b.sync(); check('deleted on a: to the trash on b', r[4] == 1 and b.r('notes/leeg.md') is None and b.r('trash/leeg.md') == 'zelfde', r)
time.sleep(1.1)
a.rm('notes/Ideeën & co 1.md'); b.w('notes/Ideeën & co 1.md', 'nieuw'); b.sync(); a.sync(); check('deleted here, changed there: the change wins', a.r('notes/Ideeën & co 1.md') == 'nieuw')
for i in range(10): a.w(f'notes/n{i}.md', str(i))
a.sync(); b.sync(); shutil.move(base + '/notes', tmp + '/away'); r = a.sync()
check('server lost its notes: nothing deleted', r[0] == 1 and len(a.ls()) == 13, (r, a.ls()))
shutil.rmtree(base + '/notes', True); shutil.move(tmp + '/away', base + '/notes'); r = a.sync(); check('folder back: fine again', r[0] == 0 and len(a.ls()) == 13, r)
sd = a.n; os.rename(sd, sd + 'x'); os.makedirs(sd); shutil.copy(sd + 'x/.sync', sd); r = a.sync(); check('empty card: nothing deleted on the server', r[0] == 1 and len(os.listdir(base + '/notes')) == 11, r)
shutil.rmtree(sd); os.rename(sd + 'x', sd)
# The note that is open stays as it is
time.sleep(1.1); b.w('notes/n1.md', 'ander'); b.sync()
c = Badge('wrong'); open(c.home + '/config/settings.txt', 'a').write('dav_pass=nee\n'); r = c.sync(); check('wrong password', r[0] == 1 and 'refuses' in r[5], r)
open(c.home + '/config/settings.txt', 'a').write('dav_url=http://127.0.0.1:1/x\n'); r = c.sync(); check('no server', r[0] == 1 and 'no connection' in r[5], r)
# Typing
d = Badge('typing'); o = d.run('key enter\ntype Hallo é\\n- een\\ntwee\\n\\nklaar **x**\nkey s ctrl\nkey cross\nkey cross\n')
check('typing, lists go on', d.r('journal/2026-08-09.md') == '# Sunday 9 August 2026\n\nHallo é\n- een\n- twee\n\nklaar **x**', repr(d.r('journal/2026-08-09.md')))
d.run('key enter\ntype !\nkey z ctrl\nkey a ctrl\nkey backspace\nkey z ctrl\nkey cross\nkey cross\n'); check('undo', d.r('journal/2026-08-09.md').endswith('**x**'), d.r('journal/2026-08-09.md'))
d.run('key triangle\ntype Test/a: b?\nkey enter\nkey circle\nkey circle\nkey cross\nkey cross\n'); check('a new note without text is not kept', d.ls() == ['journal/2026-08-09.md'], d.ls())
d.run('key triangle\ntype Test/a: b?\nkey enter\ntype x\nkey cross\nkey cross\n'); check('safe file name', 'notes/Test a b.md' in d.ls(), d.ls())

# The web page
e = Badge('web', LOGBOOK_RANDOM='482137'); e.w('notes/een.md', '# Een\n\ntekst'); e.w('journal/2026-08-08.md', 'x')
p = subprocess.Popen([here + '/build/logbook-why2025'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=e.env)
p.stdin.write('key cloud\nwait 200\n'); p.stdin.flush(); time.sleep(1)
u = 'http://127.0.0.1:8099'
def q(m, path, **k): return requests.request(m, u + path, timeout=10, **k)
import socket
idle = [socket.create_connection(('127.0.0.1', 8099)) for _ in range(3)]  # as browsers do
check('page', '<title>Logbook' in q('GET', '/').text)
check('no token, no notes', q('GET', '/api/list').status_code == 401 and q('GET', '/api/list', headers={'X-Token': ''}).status_code == 401)
check('wrong code', q('POST', '/api/login', data='000000').status_code == 403 and q('POST', '/api/login', data='').status_code == 403)
t = q('POST', '/api/login', data='482137'); H = {'X-Token': t.text}; check('login', t.status_code == 200 and len(t.text) == 32)
l = q('GET', '/api/list', headers=H).json(); check('list', {x['path'] for x in l} == {'notes/een.md', 'journal/2026-08-08.md'} and any(x['title'] == 'Een' for x in l), l)
g = q('GET', '/api/note?path=notes%2Feen.md', headers=H); check('get', g.text == '# Een\n\ntekst')
big = '# Groot é\n' + 'regel\n' * 50000
check('put with a stale tag', q('PUT', '/api/note?path=notes/een.md', headers=H | {'If-Match': '"0"'}, data='x').status_code == 412)
r = q('PUT', '/api/note?path=notes/een.md', headers=H | {'If-Match': g.headers['ETag']}, data=big.encode()); check('put', r.status_code == 200 and e.r('notes/een.md') == big, r.text)
check('new does not overwrite', q('PUT', '/api/note?path=notes/een.md', headers=H | {'If-Match': '*'}, data='x').status_code == 412)
for bad in ('../config/settings.txt', 'notes/../../config/settings.md', 'notes/..%2f..%2fx.md', 'notes/%2e%2e/x.md', '/etc/x.md', 'notes/a%00.md', 'notes/.x.md', 'trash/x.md', 'notes/a\\b.md'):
    c_ = [q(m, '/api/note?path=' + bad, headers=H | {'If-Match': '*'}, data='x').status_code for m in ('GET', 'PUT', 'DELETE')]
    check('refuses ' + bad, set(c_) == {400}, c_)
z = zipfile.ZipFile(io.BytesIO(q('GET', '/api/zip', headers=H).content)); check('zip', z.testzip() is None and z.read('notes/een.md').decode() == big and len(z.namelist()) == 2)
# the app draws, and so answers, between two lines of the script
threading.Timer(.3, lambda: (p.stdin.write('wait 100\n' * 5), p.stdin.flush())).start()
s = q('GET', '/api/screenshot', headers=H); check('screenshot', s.content[:4] == b'\x89PNG')
check('too large', q('PUT', '/api/note?path=notes/x.md', headers=H | {'If-Match': '*'}, data=b'x' * 64).status_code == 200)
r = q('DELETE', '/api/note?path=notes/een.md', headers=H | {'If-Match': r.headers['ETag']}); check('delete goes to the trash', r.status_code == 200 and e.r('trash/een.md') == big, r.text)
c_ = [q('POST', '/api/login', data='1').status_code for _ in range(7)]; check('guessing is slowed down', 429 in c_ and q('POST', '/api/login', data='482137').status_code == 429, c_)
p.stdin.write('key cross\n'); p.stdin.flush(); time.sleep(1.5)
try: q('GET', '/'); check('closed with the screen', False)
except requests.ConnectionError: check('closed with the screen', True)
p.stdin.write('key cross\n'); p.stdin.close(); p.wait(10); check('ends well', p.returncode == 0, p.returncode)
shutil.rmtree(tmp)
print('FAILED: %d' % fails if fails else 'all good'); sys.stdout.flush(); os._exit(bool(fails))
