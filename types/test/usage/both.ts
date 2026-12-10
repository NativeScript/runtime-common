// Cross-platform code with both platforms' typings in one program.
import { Args, NativeClass, types } from "ns:interop";
import { findLeakCycles, getConfig } from "ns:runtime";
import { Worker as NsWorker } from "ns:worker_threads";
import { Equals, assert } from "./expect";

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

// Each platform's findLeakCycles overload, and both platforms' modes.
const iosReport: import("ns:runtime").LeakCycleReport = findLeakCycles({ strict: true });
const androidReport: import("ns:runtime").AndroidLeakCycleReport = findLeakCycles();
assert<Equals<ReturnType<typeof getConfig<"wrapperLifetimeMode">>, "resurrecting" | "canary" | "rooted">>();
new Worker("./w.js", { ios: { priority: "utility" }, android: { priority: "background" } });

export { Both, iosReport, androidReport };
