// js-runner check for the threaded module produced by wasm-threads.
// JavaScriptCore runs this single-threaded: it checks the module shape,
// the one-time data copy, the exported stack pointer and the atomics.
(function () {
  const bytes = new Uint8Array(moduleBytes);
  const module = new WebAssembly.Module(bytes);
  const imports = WebAssembly.Module.imports(module);
  const memoryImport = imports.find(entry => entry.kind === 'memory');
  if (!memoryImport || memoryImport.module !== 'env' || memoryImport.name !== 'memory')
    throw new Error('expected an env.memory import, got ' + JSON.stringify(imports));
  const memory = new WebAssembly.Memory({initial: 64, maximum: 1024, shared: true});
  if (!(memory.buffer instanceof SharedArrayBuffer)) throw new Error('memory is not shared');
  const first = new WebAssembly.Instance(module, {env: {memory}}).exports;
  const second = new WebAssembly.Instance(module, {env: {memory}}).exports;
  if (!WebAssembly.Module.customSections || bytes.length < 8) throw new Error('bad module');
  if (first.init_memory() !== 1) throw new Error('first init_memory must copy the data');
  if (second.init_memory() !== 0) throw new Error('second init_memory must not copy again');
  if (first.constant_checksum(4) !== ((0x01234567 ^ 0x89abcdef ^ 0xdeadbeef ^ 0x0badf00d) >>> 0))
    throw new Error('constant data was not copied');
  if (!(first.__stack_pointer instanceof WebAssembly.Global)) throw new Error('__stack_pointer is not exported');
  const heap = first.heap_base();
  const view = new Uint32Array(memory.buffer);
  // Give each instance its own 64 KiB stack above the heap base.
  first.__stack_pointer.value = heap + 2 * 65536;
  second.__stack_pointer.value = heap + 3 * 65536;
  if (first.__stack_pointer.value === second.__stack_pointer.value) throw new Error('stack pointers are shared');
  const counter = heap + 16;
  first.atomic_add_loop(counter, 1000);
  second.atomic_add_loop(counter, 1000);
  if (view[counter >> 2] !== 2000) throw new Error('atomic add failed');
  const barrier = heap + 32;
  if (first.stack_check(20, 7, barrier, 1) !== 0) throw new Error('stack check failed');
  if (first.wait_word(heap + 48, 1, 0n) !== 1) throw new Error('wait on a changed value must return not-equal');
  if (first.wait_word(heap + 48, 0, 1000n) !== 2) throw new Error('wait must time out');
  if (first.simd_sum(1) !== 30) throw new Error('simd failed');
  report('spike-check: threaded module OK (heap base ' + heap + ')');
  globalThis.testDone = true;
})();
