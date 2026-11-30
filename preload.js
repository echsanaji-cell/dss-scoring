// Jembatan terbatas antara jendela dan proses utama (contextIsolation aktif).
const { contextBridge, ipcRenderer } = require('electron');

// hanya saluran yang terdaftar yang boleh dipakai jendela
const LISTEN = ['serialPress'];

contextBridge.exposeInMainWorld('dss', {
  on(channel, fn) {
    if (LISTEN.includes(channel)) ipcRenderer.on(channel, (e, data) => fn(data));
  },
});