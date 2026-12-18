// Zero-dependency Node.js auth, expiry, kill-all, and min-version gate for SRIRAMGANDHI'S TOOLKIT.
import http from 'node:http';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const PORT = Number(process.env.PORT || 8787);
const ADMIN_KEY = process.env.ADMIN_KEY || 'change-this-admin-key';
const TOKEN_SECRET = process.env.TOKEN_SECRET || 'change-this-token-secret';
const DB_PATH = path.resolve(process.env.DB_PATH || './auth_db.json');
const FIREBASE_URL = (process.env.FIREBASE_URL || '').replace(/\/$/, '');
const FIREBASE_SECRET = process.env.FIREBASE_SECRET || '';

async function loadDb() {
  if (FIREBASE_URL) {
    const q = FIREBASE_SECRET ? `?auth=${encodeURIComponent(FIREBASE_SECRET)}` : '';
    const r = await fetch(`${FIREBASE_URL}/auth_db.json${q}`);
    const data = await r.json();
    if (data && typeof data === 'object' && !data.error) {
      return { killAll: Boolean(data.killAll), minVersion: data.minVersion || '1.4.1', users: data.users || {} };
    }
    const init = { killAll: false, minVersion: '1.4.1', users: {} };
    await saveDb(init);
    return init;
  }
  if (!fs.existsSync(DB_PATH)) {
    const init = { killAll: false, minVersion: '1.4.1', users: {} };
    fs.writeFileSync(DB_PATH, JSON.stringify(init, null, 2));
    return init;
  }
  return JSON.parse(fs.readFileSync(DB_PATH, 'utf8'));
}

async function saveDb(db) {
  if (FIREBASE_URL) {
    const q = FIREBASE_SECRET ? `?auth=${encodeURIComponent(FIREBASE_SECRET)}` : '';
    await fetch(`${FIREBASE_URL}/auth_db.json${q}`, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(db)
    });
    return;
  }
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

  if (req.method === 'GET' && url.pathname === '/health') {
    return send(res, 200, { ok: true, ts: Date.now() });
  }

  if (req.method === 'GET' && url.pathname === '/admin') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    return res.end(`<!doctype html><html><head><meta charset="utf-8"><title>SRIRAMGANDHI'S TOOLKIT — Admin</title>
<style>
*{box-sizing:border-box}
body{font-family:Inter,system-ui,sans-serif;background:#07070b;color:#e4e4e7;max-width:880px;margin:28px auto;padding:16px}
.hdr{display:flex;justify-content:space-between;align-items:center;margin-bottom:16px}
.hdr h2{margin:0;font-size:18px;letter-spacing:.03em;color:#fff}
.pills{display:flex;gap:8px;align-items:center;font-size:12px}
.pill{padding:4px 10px;border-radius:999px;background:#18181b;border:1px solid #27272a}
.card{background:#111116;border:1px solid #22222a;border-radius:12px;padding:16px;margin-bottom:14px}
.card h3{margin:0 0 10px;font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:#a1a1aa}
.row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}
input,button{padding:9px 12px;border-radius:8px;border:1px solid #2e2e38;background:#09090d;color:#fff;font-size:13px}
input{flex:1;min-width:140px}input:focus{outline:none;border-color:#3b82f6}
button{background:#2563eb;border:none;font-weight:600;cursor:pointer}button:hover{filter:brightness(1.1)}
button.danger{background:#dc2626}button.ok{background:#16a34a}button.ghost{background:#27272a}button.sm{padding:5px 10px;font-size:12px}
table{width:100%;border-collapse:collapse;font-size:13px}
th,td{text-align:left;padding:10px 8px;border-bottom:1px solid #1e1e26}th{color:#71717a;font-weight:600;font-size:11px;text-transform:uppercase}
.badge{padding:3px 9px;border-radius:999px;font-size:11px;font-weight:700}
.on{background:#14532d;color:#86efac}.off{background:#7f1d1d;color:#fca5a5}
</style></head>
<body>
<div class="hdr">
  <h2>SRIRAMGANDHI'S TOOLKIT — Admin</h2>
  <div class="pills"><span class="pill" id="p-kill">Kill All: -</span><span class="pill" id="p-ver">Min Ver: -</span><span class="pill" id="p-cnt">Users: 0</span><button class="sm ghost" onclick="clearKey()">Lock</button></div>
</div>
<div class="card" id="auth-box">
  <div class="row"><input id="key" type="password" placeholder="Enter ADMIN_KEY (saved locally)"><button onclick="saveKey()">Unlock</button></div>
</div>
<div id="panel" hidden>
  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;gap:8px"><h3>Users</h3><input id="q" placeholder="Filter users..." oninput="renderUsers()" style="max-width:200px;padding:5px 9px;font-size:12px"><button class="sm ghost" onclick="loadStatus()">Refresh</button></div>
    <table><thead><tr><th>User</th><th>Status</th><th>Expires</th><th>Last Seen</th><th>Actions</th></tr></thead><tbody id="users"></tbody></table>
  </div>
  <div class="card">
    <h3>Create / Update User</h3>
    <div class="row"><input id="u" placeholder="Username"><input id="p" placeholder="Password"><input id="expDate" type="date" title="Expires at end of selected day"><button class="sm ghost" onclick="setMins(2)">+2m</button><button class="sm ghost" onclick="setDays(1)">+1d</button><button class="sm ghost" onclick="setDays(7)">+7d</button><button class="sm ghost" onclick="setDays(30)">+30d</button><button class="sm ghost" onclick="clearExp()">Never</button><button onclick="saveUser()">Save User</button></div>
  </div>
  <div class="card">
    <h3>Global Controls</h3>
    <div class="row"><button class="danger" onclick="setKill(true)">KILL ALL</button><button class="ok" onclick="setKill(false)">UNLOCK ALL</button><input id="mv" placeholder="Min Version (e.g. 1.4.2)"><button onclick="setMinVer()">Set Min Version</button></div>
  </div>
</div>
<script>
const K='sg_admin_key';
const h=()=>({'Content-Type':'application/json','X-Admin-Key':localStorage.getItem(K)||''});
function saveKey(){localStorage.setItem(K,document.getElementById('key').value.trim());loadStatus();}
function clearKey(){localStorage.removeItem(K);document.getElementById('auth-box').hidden=false;document.getElementById('panel').hidden=true;}
let allUsers=[];
let customExpIso=null;
function setMins(m){customExpIso=new Date(Date.now()+m*60000).toISOString();document.getElementById('expDate').value='';}
function setDays(n){customExpIso=null;const d=new Date(Date.now()+n*86400000);document.getElementById('expDate').value=d.toISOString().slice(0,10);}
function clearExp(){customExpIso=null;document.getElementById('expDate').value='';}
function renderUsers(){
  const q=(document.getElementById('q').value||'').toLowerCase();
  const list=allUsers.filter(x=>x.username.toLowerCase().includes(q));
  document.getElementById('users').innerHTML=list.map(x=>\`<tr>
    <td><b>\${x.username}</b></td>
    <td><span class="badge \${x.enabled?'on':'off'}">\${x.enabled?'ACTIVE':'KILLED'}</span></td>
    <td>\${x.expiresAt?new Date(x.expiresAt).toLocaleString():'Never'}</td>
    <td>\${x.lastSeen?new Date(x.lastSeen).toLocaleString():'Never'}</td>
    <td class="row"><button class="sm \${x.enabled?'danger':'ok'}" onclick="toggle('\${x.username}',\${!x.enabled})">\${x.enabled?'Kill':'Enable'}</button>
        <button class="sm ghost" onclick="logoutUser('\${x.username}')">Logout</button>
        <button class="sm ghost" onclick="resetDev('\${x.username}')">Reset HWID</button>
        <button class="sm ghost" onclick="del('\${x.username}')">Delete</button></td>
  </tr>\`).join('');
}
async function loadStatus(){
  if(!localStorage.getItem(K))return;
  const r=await fetch('/admin/status',{headers:h()});
  if(!r.ok){clearKey();return;}
  const d=await r.json();
  allUsers=d.users||[];
  document.getElementById('auth-box').hidden=true;
  document.getElementById('panel').hidden=false;
  document.getElementById('p-kill').textContent='Kill All: '+(d.killAll?'ON':'OFF');
  document.getElementById('p-ver').textContent='Min Ver: '+d.minVersion;
  document.getElementById('p-cnt').textContent='Users: '+allUsers.length;
  renderUsers();
}
async function saveUser(){
  const dv=document.getElementById('expDate').value;
  const expiresAt=customExpIso||(dv?dv+'T23:59:59.999Z':null);
  await fetch('/admin/users',{method:'POST',headers:h(),body:JSON.stringify({username:u.value,password:p.value,expiresAt})});
  u.value='';p.value='';customExpIso=null;loadStatus();
}
setInterval(loadStatus,15000);
async function toggle(username,enabled){await fetch('/admin/user-toggle',{method:'POST',headers:h(),body:JSON.stringify({username,enabled})});loadStatus();}
async function logoutUser(username){await fetch('/admin/user-logout',{method:'POST',headers:h(),body:JSON.stringify({username})});loadStatus();}
async function resetDev(username){await fetch('/admin/user-reset-device',{method:'POST',headers:h(),body:JSON.stringify({username})});loadStatus();}
async function del(username){await fetch('/admin/user-delete',{method:'POST',headers:h(),body:JSON.stringify({username})});loadStatus();}
async function setKill(v){await fetch('/admin/kill-all',{method:'POST',headers:h(),body:JSON.stringify({killAll:v})});loadStatus();}
async function setMinVer(){await fetch('/admin/min-version',{method:'POST',headers:h(),body:JSON.stringify({minVersion:mv.value})});loadStatus();}
loadStatus();
</script></body></html>`);
  }

  try {
    if (req.method === 'POST' && url.pathname === '/auth/login') {
      const { username, password, version, deviceId } = await readJson(req);
      const uname = String(username || '').trim().toLowerCase();
      const db = await loadDb();
      const user = db.users[uname] || Object.entries(db.users).find(([k]) => k.toLowerCase() === uname)?.[1];
      if (!user || !verifyPassword(String(password || ''), user.passwordHash)) {
        return send(res, 401, { ok: false, code: 'INVALID_CREDENTIALS', message: 'Invalid ID or password.' });
      }
      const gate = checkAccess(db, user, version);
      if (!gate.ok) return send(res, 403, gate);
      if (deviceId) {
        if (!user.deviceId) user.deviceId = String(deviceId);
        else if (user.deviceId !== String(deviceId)) {
          return send(res, 403, { ok: false, code: 'DEVICE_MISMATCH', message: 'Account bound to another device.' });
        }
      }

      const token = signToken({ u: uname, tv: user.tokenVersion || 0, iat: Date.now() });
      user.lastSeen = new Date().toISOString();
      await saveDb(db);
      return send(res, 200, { ok: true, token, expiresAt: user.expiresAt || null, minVersion: db.minVersion });
    }

    if (req.method === 'POST' && url.pathname === '/auth/check') {
      const { token, version } = await readJson(req);
      const payload = verifyToken(token);
      if (!payload) return send(res, 401, { ok: false, code: 'INVALID_TOKEN', message: 'Session invalid.' });
      const db = await loadDb();
      const user = db.users[payload.u];
      if (!user || (payload.tv || 0) !== (user.tokenVersion || 0)) {
        return send(res, 401, { ok: false, code: 'LOGGED_OUT', message: 'Logged out by admin.' });
      }
      const gate = checkAccess(db, user, version);
      if (!gate.ok) return send(res, 403, gate);
      user.lastSeen = new Date().toISOString();
      await saveDb(db);
      return send(res, 200, { ok: true, minVersion: db.minVersion });
    }

    if (url.pathname.startsWith('/admin/')) {
      if (req.headers['x-admin-key'] !== ADMIN_KEY) {
        return send(res, 401, { ok: false, message: 'Unauthorized' });
      }
      const db = await loadDb();

      if (req.method === 'GET' && url.pathname === '/admin/status') {
        const users = Object.entries(db.users).map(([name, u]) => ({
          username: name,
          enabled: u.enabled,
          expiresAt: u.expiresAt || null,
          lastSeen: u.lastSeen || null
        }));
        return send(res, 200, { killAll: db.killAll, minVersion: db.minVersion, users });
      }
      if (req.method === 'POST' && url.pathname === '/admin/user-toggle') {
        const { username, enabled } = await readJson(req);
        if (!db.users[username]) return send(res, 404, { ok: false, message: 'User not found' });
        db.users[username].enabled = Boolean(enabled);
        await saveDb(db);
        return send(res, 200, { ok: true, username, enabled: db.users[username].enabled });
      }
      if (req.method === 'POST' && url.pathname === '/admin/user-logout') {
        const { username } = await readJson(req);
        if (!db.users[username]) return send(res, 404, { ok: false, message: 'User not found' });
        db.users[username].tokenVersion = (db.users[username].tokenVersion || 0) + 1;
        await saveDb(db);
        return send(res, 200, { ok: true, username });
      }
      if (req.method === 'POST' && url.pathname === '/admin/user-reset-device') {
        const { username } = await readJson(req);
        if (!db.users[username]) return send(res, 404, { ok: false, message: 'User not found' });
        delete db.users[username].deviceId;
        await saveDb(db);
        return send(res, 200, { ok: true, username });
      }
      if (req.method === 'POST' && url.pathname === '/admin/user-delete') {
        const { username } = await readJson(req);
        delete db.users[username];
        await saveDb(db);
        return send(res, 200, { ok: true, username });
      }
      if (req.method === 'POST' && url.pathname === '/admin/users') {
        const { username, password, expiresAt = null, enabled = true } = await readJson(req);
        if (!username || !password) return send(res, 400, { ok: false, message: 'username and password required' });
        db.users[username] = { passwordHash: hashPassword(password), expiresAt, enabled: Boolean(enabled) };
        await saveDb(db);
        return send(res, 200, { ok: true, username, expiresAt, enabled: Boolean(enabled) });
      }
      if (req.method === 'POST' && url.pathname === '/admin/kill-all') {
        const { killAll } = await readJson(req);
        db.killAll = Boolean(killAll);
        await saveDb(db);
        return send(res, 200, { ok: true, killAll: db.killAll });
      }
      if (req.method === 'POST' && url.pathname === '/admin/min-version') {
        const { minVersion } = await readJson(req);
        db.minVersion = String(minVersion || '1.4.1');
        await saveDb(db);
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
