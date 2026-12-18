// Imported first by entry.js: a minimal window/document so Strudel's mousex/mousey/keyDown signals
// register their listeners inside QuickJS. The plugin forwards the editor's mouse and key events
// through __strudelDispatch(type, event).
const listeners = {};
const addEventListener = (type, fn) => (listeners[type] ??= []).push(fn);
// Strudel's logger dispatches CustomEvents on document; keep the messages for the editor's console.
const logs = [];
globalThis.CustomEvent ??= class CustomEvent {
  constructor(type, init) {
    this.type = type;
    this.detail = init?.detail;
  }
};
const dispatchEvent = (e) => logs.length < 200 && logs.push(String(e.detail?.message ?? ''));
globalThis.__strudelLogs = () => JSON.stringify(logs.splice(0));
globalThis.document = { addEventListener, dispatchEvent, body: { clientWidth: 1, clientHeight: 1 } };
globalThis.window = { addEventListener };
globalThis.__strudelDispatch = (type, event) => (listeners[type] || []).forEach((fn) => fn(event));
