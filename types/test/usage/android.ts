// The Android augmentations on top of the shared contract.
import { Args, NativeClass, initializer } from "ns:interop";
import { Worker as NsWorker } from "ns:worker_threads";
import { Equals, assert } from "./expect";

declare class JavaObject {
  constructor(options?: Args);
}
declare class Runnable {
  constructor(implementation: { run(): void });
  constructor();
}

@NativeClass({ android: { interfaces: [Runnable] } })
class Task extends JavaObject {
  run() {}
}

// @ts-expect-error the class must implement the interfaces `android.interfaces` lists
@NativeClass({ android: { interfaces: [Runnable] } })
class Lazy extends JavaObject {}

@NativeClass()
class Created extends JavaObject {
  constructor(options: Args) {
    super(options);
    const signature = options[initializer.native]?.signature;
    assert<Equals<typeof signature, string | null | undefined>>();
  }
}

declare const classOptions: androidNative.ClassOptions<[number]>;
assert<Equals<typeof classOptions[typeof initializer.args], [number] | undefined>>();

new NsWorker("./w.js", { android: { priority: "lessFavorable" } });
new Worker("./w.js", { androidPriority: 10 });
// @ts-expect-error not an android.os.Process priority name
new Worker("./w.js", { android: { priority: "utility" } });

export { Task, Lazy, Created };
