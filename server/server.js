// Zero-dependency Node.js auth, expiry, kill-all, and min-version gate for SRIRAMGANDHI'S TOOLKIT.
import http from 'node:http';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const PORT = Number(process.env.PORT || 8787);
const ADMIN_KEY = process.env.ADMIN_KEY || 'change-this-admin-key';
const TOKEN_SECRET = process.env.TOKEN_SECRET || 'change-this-token-secret';
const DB_PATH = path.resolve(process.env.DB_PATH || './auth_db.json');

function loadDb() {
  if (!fs.existsSync(DB_PATH)) {
    const init = { killAll: false, minVersion: '1.4.1', users: {} };
    fs.writeFileSync(DB_PATH, JSON.stringify(init, null, 2));
    return init;
  }
  return JSON.parse(fs.readFileSync(DB_PATH, 'utf8'));
}

function saveDb(db) {
  fs.writeFileSync(DB_PATH, JSON.stringify(db, null, 2));
}

function hashPassword(password, salt = crypto.randomBytes(16).toString('hex')) {
  const derived = crypto.scryptSync(password, salt, 64).toString('hex');
  return `${salt}:${derived}`;
}

function verifyPassword(password, stored) {
  const [salt, hash] = String(stored || '').split(':');
  if (!salt || !hash) return false;
  const derived = crypto.scryptSync(password, salt, 64);
  const expected = Buffer.from(hash, 'hex');
  return derived.length === expected.length && crypto.timingSafeEqual(derived, expected);
}

function compareSemver(a, b) {
  const pa = String(a || '0.0.0').replace(/^v/, '').split('.').map(n => parseInt(n, 10) || 0);
  const pb = String(b || '0.0.0').replace(/^v/, '').split('.').map(n => parseInt(n, 10) || 0);
  for (let i = 0; i < 3; i++) {
    if ((pa[i] || 0) !== (pb[i] || 0)) return (pa[i] || 0) - (pb[i] || 0);
  }
  return 0;
}

function signToken(payload) {
  const body = Buffer.from(JSON.stringify(payload)).toString('base64url');
  const sig = crypto.createHmac('sha256', TOKEN_SECRET).update(body).digest('base64url');
  return `${body}.${sig}`;
}

function verifyToken(token) {
  const [body, sig] = String(token || '').split('.');
  if (!body || !sig) return null;
  const expected = crypto.createHmac('sha256', TOKEN_SECRET).update(body).digest('base64url');
  if (sig.length !== expected.length || !crypto.timingSafeEqual(Buffer.from(sig), Buffer.from(expected))) {
    return null;
  }
  return JSON.parse(Buffer.from(body, 'base64url').toString('utf8'));
}

function readJson(req) {
  return new Promise((resolve, reject) => {
    let raw = '';
    req.on('data', chunk => {
      raw += chunk;
      if (raw.length > 65536) {
        req.destroy();
        reject(new Error('Payload too large'));
      }
    });
    req.on('end', () => {
      try {
        resolve(raw ? JSON.parse(raw) : {});
      } catch {
        reject(new Error('Invalid JSON'));
      }
    });
  });
}

function send(res, status, obj) {
  res.writeHead(status, {
    'Content-Type': 'application/json',
    'Access-Control-Allow-Origin': '*',
    'Access-Control-Allow-Headers': 'Content-Type, X-Admin-Key, Authorization',
    'Access-Control-Allow-Methods': 'GET, POST, OPTIONS'
  });
  res.end(JSON.stringify(obj));
}

function checkAccess(db, user, clientVersion) {
  if (db.killAll) return { ok: false, code: 'KILL_ALL', message: 'Access disabled by administrator.' };
  if (compareSemver(clientVersion, db.minVersion) < 0) {
    return { ok: false, code: 'UPDATE_REQUIRED', message: `Update required (min ${db.minVersion}).`, minVersion: db.minVersion };
  }
  if (!user || !user.enabled) return { ok: false, code: 'DISABLED', message: 'Account disabled.' };
  if (user.expiresAt && Date.now() > Date.parse(user.expiresAt)) {
    return { ok: false, code: 'EXPIRED', message: 'Account expired.' };
  }
  return { ok: true };
}

const server = http.createServer(async (req, res) => {
  if (req.method === 'OPTIONS') return send(res, 204, {});
  const url = new URL(req.url, `http://${req.headers.host}`);

  if (req.method === 'GET' && url.pathname === '/admin') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    return res.end(`<!doctype html><html><head><meta charset="utf-8"><title>SRIRAMGANDHI'S TOOLKIT — Admin</title>
<style>body{font-family:system-ui,sans-serif;background:#09090b;color:#f4f4f5;max-width:520px;margin:40px auto;padding:16px}
.card{background:#18181b;border:1px solid #27272a;border-radius:12px;padding:16px;margin-bottom:14px}
input,button{width:100%;box-sizing:border-box;padding:9px;margin:6px 0;border-radius:8px;border:1px solid #3f3f46;background:#09090b;color:#fff}
button{background:#2563eb;border:none;font-weight:600;cursor:pointer}button.danger{background:#dc2626}</style></head>
<body><h2>SRIRAMGANDHI'S TOOLKIT — Admin</h2>
<div class="card"><input id="key" type="password" placeholder="ADMIN_KEY"><button onclick="loadStatus()">Refresh Status</button><pre id="status"></pre></div>
<div class="card"><h3>Create / Update User</h3><input id="u" placeholder="Username"><input id="p" placeholder="Password"><input id="exp" placeholder="Expires ISO (e.g. 2026-12-31T23:59:59Z)"><button onclick="saveUser()">Save User</button></div>
<div class="card"><h3>Global Controls</h3><button class="danger" onclick="setKill(true)">KILL ALL (LOCK EVERYONE)</button><button onclick="setKill(false)">UNLOCK ALL</button>
<input id="mv" placeholder="Min Version (e.g. 1.4.2)"><button onclick="setMinVer()">Set Min Version</button></div>
<script>
const h=()=>({'Content-Type':'application/json','X-Admin-Key':document.getElementById('key').value});
async function loadStatus(){const r=await fetch('/admin/status',{headers:h()});document.getElementById('status').textContent=await r.text();}
async function saveUser(){const r=await fetch('/admin/users',{method:'POST',headers:h(),body:JSON.stringify({username:u.value,password:p.value,expiresAt:exp.value||null})});alert(await r.text());loadStatus();}
async function setKill(v){const r=await fetch('/admin/kill-all',{method:'POST',headers:h(),body:JSON.stringify({killAll:v})});alert(await r.text());loadStatus();}
async function setMinVer(){const r=await fetch('/admin/min-version',{method:'POST',headers:h(),body:JSON.stringify({minVersion:mv.value})});alert(await r.text());loadStatus();}
</script></body></html>`);
  }

  try {
    if (req.method === 'POST' && url.pathname === '/auth/login') {
      const { username, password, version } = await readJson(req);
      const db = loadDb();
      const user = db.users[String(username || '')];
      if (!user || !verifyPassword(String(password || ''), user.passwordHash)) {
        return send(res, 401, { ok: false, code: 'INVALID_CREDENTIALS', message: 'Invalid ID or password.' });
      }
      const gate = checkAccess(db, user, version);
      if (!gate.ok) return send(res, 403, gate);

      const token = signToken({ u: username, iat: Date.now() });
      return send(res, 200, { ok: true, token, expiresAt: user.expiresAt || null, minVersion: db.minVersion });
    }

    if (req.method === 'POST' && url.pathname === '/auth/check') {
      const { token, version } = await readJson(req);
      const payload = verifyToken(token);
      if (!payload) return send(res, 401, { ok: false, code: 'INVALID_TOKEN', message: 'Session invalid.' });
      const db = loadDb();
      const gate = checkAccess(db, db.users[payload.u], version);
      if (!gate.ok) return send(res, 403, gate);
      return send(res, 200, { ok: true, minVersion: db.minVersion });
    }

    if (url.pathname.startsWith('/admin/')) {
      if (req.headers['x-admin-key'] !== ADMIN_KEY) {
        return send(res, 401, { ok: false, message: 'Unauthorized' });
      }
      const db = loadDb();

      if (req.method === 'GET' && url.pathname === '/admin/status') {
        return send(res, 200, { killAll: db.killAll, minVersion: db.minVersion, userCount: Object.keys(db.users).length });
      }
      if (req.method === 'POST' && url.pathname === '/admin/users') {
        const { username, password, expiresAt = null, enabled = true } = await readJson(req);
        if (!username || !password) return send(res, 400, { ok: false, message: 'username and password required' });
        db.users[username] = { passwordHash: hashPassword(password), expiresAt, enabled: Boolean(enabled) };
        saveDb(db);
        return send(res, 200, { ok: true, username, expiresAt, enabled: Boolean(enabled) });
      }
      if (req.method === 'POST' && url.pathname === '/admin/kill-all') {
        const { killAll } = await readJson(req);
        db.killAll = Boolean(killAll);
        saveDb(db);
        return send(res, 200, { ok: true, killAll: db.killAll });
      }
      if (req.method === 'POST' && url.pathname === '/admin/min-version') {
        const { minVersion } = await readJson(req);
        db.minVersion = String(minVersion || '1.4.1');
        saveDb(db);
        return send(res, 200, { ok: true, minVersion: db.minVersion });
      }
    }

    return send(res, 404, { ok: false, message: 'Not found' });
  } catch (err) {
    return send(res, 400, { ok: false, message: err.message });
  }
});

server.listen(PORT, () => {
  console.log(`SRIRAMGANDHI'S TOOLKIT auth server listening on :${PORT}`);
});
