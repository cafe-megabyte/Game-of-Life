// Compute worker (plan 5.2): runs Hashlife tasks, raster tiles and viewport
// extraction from the shared work-stealing pool. It blocks inside WASM while
// idle (memory.atomic.wait32) and posts a message whenever it finishes a job.
self.onmessage = ({data}) => {
  const {module, memory, id} = data;
  const exports = new WebAssembly.Instance(module, {env: {memory, host_write() {}}}).exports;
  exports.init_memory();  // a no-op here: the coordinator copied the data
  exports.__stack_pointer.value = exports.worker_stack_top(id);
  self.postMessage({ready: id});
  for (;;) {
    const result = exports.worker_run(id);
    if (!result) break;
    self.postMessage({done: result - 1});
  }
  self.postMessage({stopped: id});
};
