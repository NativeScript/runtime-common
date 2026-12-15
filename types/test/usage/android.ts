// The Android augmentations on top of the shared contract.
import { Args, ClassOptions, NativeClass, NativeInit, NativeOptions, initializer } from "ns:interop";
import { JavaArray, long as androidLong, newJavaArray } from "ns:interop/android";
import { getWrapperClassCounts, getWrapperLifetimeStats, prepareHeapSnapshot } from "ns:runtime";
import { Worker as NsWorker } from "ns:worker_threads";
import { Equals, accepts, assert } from "./expect";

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

// Over a Java base with a no-argument constructor.
declare class Context {}
declare class Plain {
  constructor(options: ClassOptions);
  constructor();
}
@NativeClass()
class Owned extends Plain {
  owner?: string;
  constructor(options: Args<{ owner: string }>) {
    super(options);
    if (!options[initializer.native]) this.owner = options.owner;
  }
}
new Owned({ owner: "me" });

// Over a Java base without one: only Java's construction passes options on.
declare class ContextOnly {
  constructor(options: NativeOptions);
  constructor(context: Context);
}
@NativeClass()
class Badge extends ContextOnly {
  label?: string;
  constructor(options: Args<{ context: Context; label: string }>) {
    if (options[initializer.native]) super(options);
    else {
      super(options.context);
      this.label = options.label;
    }
  }
}
new Badge({ context: new Context(), label: "new" });
declare const classOptions: ClassOptions;
assert<Equals<(typeof classOptions)[typeof initializer.native], NativeInit | undefined>>();

const casts = [long(1), long("123456789012"), byte(1), short(1), char("a"), float(1), double(1)];
accepts<JavaArray<any>>(Array.create("byte", 4));
const legacyArray: number[] = Array.create("int", 4);
accepts<JavaArray<any>>(newJavaArray(Runnable, 3));
declare const bytes: JavaArray<number>;
accepts<number>(bytes[0]);
accepts<number>(bytes.length);
// The fallback declarations the generated typings ship merge with these.
declare const branded: { readonly "ns:interop.ClassOptions"?: never };
accepts<ClassOptions>(branded);
// @ts-expect-error an ordinary argument is not options
accepts<ClassOptions>("context");
// @ts-expect-error JS-created options lack [initializer.native]
accepts<NativeOptions>({});
accepts<typeof long>(androidLong);
// @ts-expect-error a length is required
newJavaArray("int");

accepts<number>(getWrapperLifetimeStats().weakened);
accepts<number>(getWrapperLifetimeStats().canaryRebuilds);
accepts<number>(getWrapperClassCounts()["java.lang.Object"]!.canaries);
accepts<number>(prepareHeapSnapshot({ timeoutMs: 5000 }).javaNodes + prepareHeapSnapshot().dumpBytes);

new NsWorker("./w.js", { android: { priority: "lessFavorable" } });
new Worker("./w.js", { androidPriority: 10 });
// @ts-expect-error not an android.os.Process priority name
new Worker("./w.js", { android: { priority: "utility" } });

export { Task, Lazy, Created, casts, legacyArray };
