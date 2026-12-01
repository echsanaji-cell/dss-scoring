// Jembatan terbatas antara jendela dan proses utama (contextIsolation aktif).
const { contextBridge, ipcRenderer } = require('electron');

// tiap halaman hanya mendapat saluran yang benar-benar ia pakai
const ALLOW = {
  'operator.html': {
    on: ['state', 'tournament'],
    invoke: ['getState', 'getTournament', 'schedule:import', 'schedule:template', 'results:export', 'saveRecord'],
    send: ['cmd', 'openDevTest', 'openDraw', 'openScoreboard', 'serialPress', 'testState'],
  }, // tanpa daftar cmds: operator boleh semua perintah pertandingan
  'devtest.html': { on: ['serialPress'] },
  'scoreboard.html': {
    on: ['state', 'whistle', 'testState', 'serialPress'],
    invoke: ['getState'],
    send: ['cmd', 'fullscreen'],
    cmds: ['start', 'pause'], // scoreboard hanya boleh memulai dan menjeda
  },
  'drawing.html': {
    on: ['draw:changed'],
    invoke: ['cabutJadwal', 'clearLogo', 'exportHasil', 'exportMedali', 'exportPaket', 'exportSemuaArena', 'get', 'getKop',
      'importHasil', 'importPaket', 'importPeserta', 'kirimJadwal', 'pickLogo', 'reset', 'savePdf', 'sentKeys', 'set',
      'setEventName', 'templatePeserta'].map((name) => 'draw:' + name),
  },
};
const allow = ALLOW[location.pathname.split('/').pop()] || {};
const ok = (kind, channel) => (allow[kind] || []).includes(channel);

contextBridge.exposeInMainWorld('dss', {
  on(channel, fn) {
    if (ok('on', channel)) ipcRenderer.on(channel, (e, data) => fn(data));
  },
  invoke(channel, ...args) {
    return ok('invoke', channel) ? ipcRenderer.invoke(channel, ...args) : Promise.reject(new Error('Saluran tidak diizinkan'));
  },
  send(channel, ...args) {
    if (!ok('send', channel)) return;
    if (channel === 'cmd' && allow.cmds && !allow.cmds.includes(args[0])) return;
    ipcRenderer.send(channel, ...args);
  },
});