// Cross-platform code with both platforms' typings in one program.
import { Args, NativeClass, types } from "ns:interop";
import { Worker as NsWorker } from "ns:worker_threads";

declare class Base {
  constructor(options?: Args);
}
declare class Runnable {
  constructor(implementation: { run(): void });
  constructor();
}

@NativeClass({
  ios: { exposedMethods: { run: { returns: types.void } } },
  android: { interfaces: [Runnable] },
})
class Both extends Base {
  run() {}
}

new NsWorker("./w.js", { ios: { priority: "utility" }, android: { priority: "background" } });
new Worker("./w.js", { ios: { priority: "utility" }, android: { priority: "background" } });

export { Both };
