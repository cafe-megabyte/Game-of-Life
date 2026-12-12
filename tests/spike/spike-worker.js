// Milestone 0 spike worker: instantiates the shared module, takes its own
// stack, and runs the requested test against the shared memory.
self.onmessage = ({data}) => {
  const {module, memory, index, task} = data;
  try {
    const exports = new WebAssembly.Instance(module, {env: {memory}}).exports;
    exports.init_memory();
    exports.__stack_pointer.value = task.stackTop;
    let result;
    if (task.kind === 'add') { exports.atomic_add_loop(task.counter, task.count); result = 0; }
    else if (task.kind === 'stack') result = exports.stack_check(task.depth, index + 1, task.barrier, task.parties);
    else if (task.kind === 'wait') result = exports.wait_word(task.word, 0, BigInt(5e9));
    else if (task.kind === 'checksum') result = exports.constant_checksum(4);
    self.postMessage({index, result});
  } catch (error) {
    self.postMessage({index, error: String(error)});
  }
};
