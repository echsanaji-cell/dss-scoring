// Jembatan terbatas antara jendela dan proses utama (contextIsolation aktif).
const { contextBridge, ipcRenderer } = require('electron');

// tiap halaman hanya mendapat saluran yang benar-benar ia pakai
const ALLOW = {
  'devtest.html': { on: ['serialPress'] },
  'scoreboard.html': {
    on: ['state', 'whistle', 'testState', 'serialPress'],
    invoke: ['getState'],
    send: ['cmd', 'fullscreen'],
    cmds: ['start', 'pause'], // scoreboard hanya boleh memulai dan menjeda
  },
};
const allow = ALLOW[location.pathname.split('/').pop()] || {};
const ok = (kind, channel) => (allow[kind] || []).includes(channel);

contextBridge.exposeInMainWorld('dss', {
  on(channel, fn) {
    if (ok('on', channel)) ipcRenderer.on(channel, (e, data) => fn(data));
  },
  invoke(channel) {
    return ok('invoke', channel) ? ipcRenderer.invoke(channel) : Promise.reject(new Error('Saluran tidak diizinkan'));
  },
  send(channel, ...args) {
    if (!ok('send', channel)) return;
    if (channel === 'cmd' && !ok('cmds', args[0])) return;
    ipcRenderer.send(channel, ...args);
  },
});