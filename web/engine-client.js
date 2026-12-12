// Promise-based RPC to the coordinator worker: {id, method, args} out,
// {id, result | error} back; messages without an id are events.

export class EngineError extends Error {
  constructor({message, code, detail}) { super(message); this.code = code; this.detail = detail; }
}

export function createEngineClient(worker) {
  let nextId = 1;
  const pending = new Map(), listeners = new Set();
  worker.onmessage = ({data}) => {
    if (data?.id === undefined) { for (const listener of listeners) listener(data); return; }
    const entry = pending.get(data.id);
    if (!entry) return;
    pending.delete(data.id);
    if (data.error) entry.reject(new EngineError(data.error)); else entry.resolve(data.result);
  };
  worker.onerror = event => {
    const error = new EngineError({message: event.message || 'engine worker failed', code: 0});
    for (const entry of pending.values()) entry.reject(error);
    pending.clear();
    for (const listener of listeners) listener({event: 'error', code: 0, message: error.message});
  };
  return {
    call(method, args = [], transfer = []) {
      return new Promise((resolve, reject) => {
        const id = nextId++;
        pending.set(id, {resolve, reject});
        worker.postMessage({id, method, args}, transfer);
      });
    },
    on(listener) { listeners.add(listener); return () => listeners.delete(listener); },
    dispose() {
      worker.terminate();
      const error = new EngineError({message: 'disposed', code: 0});
      for (const entry of pending.values()) entry.reject(error);
      pending.clear();
      listeners.clear();
    },
  };
}
