// The shared contract, checked in every configuration.
import {
  Args,
  FunctionReference,
  NativeBornOptions,
  NativeClass,
  NativeInit,
  Pointer,
  Reference,
  StructType,
  alloc,
  free,
  handleof,
  initializer,
  sizeof,
  stringFromCString,
  types,
} from "ns:interop";
import { createPumpingRequire, createRequire, configureLoader, invalidateModules } from "ns:module";
import { namespace, resolve, tryResolve } from "ns:native";
import { escapeException, getConfig, getWrapperClassCounts, getWrapperLifetimeStats, prepareHeapSnapshot, setConfig } from "ns:runtime";
import { URL as NsURL, URLSearchParams as NsURLSearchParams, fileURLToPath, pathToFileURL } from "ns:url";
import { TextDecoder, TextEncoder, format, inspect } from "ns:util";
import { Worker as NsWorker, WorkerErrorEvent, WorkerMessageEvent } from "ns:worker_threads";
import { Equals, accepts, assert } from "./expect";

// Stand-ins for SDK typings: a native base class taking the options object,
// and the generated registration of two native namespaces.
interface ViewInitializers {
  frame?: { x: number; y: number };
}
declare class NativeView {
  constructor(options?: Args<{}, ViewInitializers>);
  layout(): void;
}
declare class NativeButton extends NativeView {}

declare module "ns:native" {
  interface NativeModules {
    "ns:native/ios/UIKit": { NativeView: typeof NativeView; NativeButton: typeof NativeButton };
    "ns:native/test/Widgets": { Button: typeof NativeButton };
  }
}

// ns:interop: the FFI.
const p: Pointer = new Pointer(0x1000).add(8);
accepts<bigint>(p.toBigInt());
const owned = alloc(16);
accepts<Pointer>(owned);
free(new Pointer());
accepts<number>(sizeof(types.int32));
accepts<Pointer>(handleof(owned));
accepts<string>(stringFromCString(p, 4));
const ref = new Reference(types.double, 1.5);
assert<Equals<typeof ref, Reference<number>>>();
const fn = new FunctionReference((x: number) => x * 2);
accepts<(...params: any[]) => any>(fn);
interface Point {
  x: number;
  y: number;
}
declare const PointType: StructType<Point>;
accepts<Point>(new PointType({ x: 1, y: 2 }));
accepts<Point>(new PointType({ y: 2 }));
// @ts-expect-error a struct has only its own fields
new PointType({ z: 3 });
interface Path {
  origin: Point;
  points: Reference<Point>;
  next: Pointer | Reference<Path> | null;
}
declare const PathType: StructType<Path>;
accepts<Path>(new PathType({ origin: { x: 1 }, points: [{ x: 1, y: 2 }, { y: 3 }], next: p }));
// @ts-expect-error an array is not a pointer
new PathType({ next: [1] });
accepts<boolean>(PointType.equals(new PointType(), new PointType(p)));

// NativeClass: decorator, factory and plain-call forms.
@NativeClass
class Plain extends NativeView {}

@NativeClass({ name: "NSPlainNamed", eager: true, id: "app/views.ts#Named" })
class Named extends NativeView {}

const Called = NativeClass(class extends NativeView {});
const CalledWithOptions = NativeClass({ name: "NSCalled" })(class extends NativeView {});
accepts<typeof NativeView>(Called);
accepts<typeof NativeView>(CalledWithOptions);

// Args narrows on `[initializer.native]`: the class's own options exist only
// when JS called `new`.
@NativeClass()
class Cell extends NativeView {
  owner: string | undefined;
  constructor(options: Args<{ owner: string }, ViewInitializers>) {
    super(options);
    const native = options[initializer.native];
    if (!native) {
      this.owner = options.owner;
      accepts<ViewInitializers | undefined>(options[initializer.args]);
    } else {
      accepts<NativeInit>(native);
      accepts<readonly unknown[]>(native.args);
      // @ts-expect-error a natively created instance carries only the runtime's entries
      options.owner;
    }
  }
}
new Cell({ owner: "list", [initializer.args]: { frame: { x: 0, y: 0 } } });

// @ts-expect-error a native class's constructor must take the options object, not positional arguments
@NativeClass
class Positional extends NativeView {
  constructor(_title: string) {
    super();
  }
}

// @ts-expect-error the same check for the plain-call form
NativeClass(class extends NativeView { constructor(_title: string) { super(); } });

// @ts-expect-error unknown options are rejected
NativeClass({ notAnOption: true });

// @ts-expect-error only the runtime creates a NativeInit
const forged: NativeBornOptions = { [initializer.native]: { args: [] } };

// ns:native: lookups by specifier, typed through NativeModules.
accepts<typeof NativeButton>(namespace("ns:native/test/Widgets").Button);
accepts<Readonly<Record<string, unknown>>>(namespace("ns:native/test/Unregistered"));
const Button = resolve("ns:native/test/Widgets/Button");
assert<Equals<typeof Button, typeof NativeButton>>();
const CanonicalView = resolve("ns:native/ios/UIKit/NativeView");
assert<Equals<typeof CanonicalView, typeof NativeView>>();
const maybe = tryResolve("ns:native/test/Widgets/Button");
assert<Equals<typeof maybe, typeof NativeButton | undefined>>();
const unknownSymbol = resolve("ns:native/test/Widgets/Missing");
assert<Equals<typeof unknownSymbol, unknown>>();

// ns:runtime: the shared keys and diagnostics.
setConfig("debug", "esm,fetch");
accepts<ReturnType<typeof getConfig<"wrapperLifetimeMode">>>("resurrecting");
accepts<ReturnType<typeof getConfig<"wrapperLifetimeMode">>>("canary");
accepts<unknown>(getConfig("someFutureKey"));
// @ts-expect-error a known key's value domain is checked
setConfig("wrapperLifetimeScope", "some");
accepts<number>(getWrapperLifetimeStats().canaryStates);
accepts<number>(getWrapperClassCounts()["UIView"]!.wrappers);
accepts<boolean>(prepareHeapSnapshot().armed);
prepareHeapSnapshot({ timeoutMs: 5000 });
accepts<Error>(escapeException(new Error("x")));

// ns:module
configureLoader({ importMap: { imports: { lodash: "http://localhost/lodash.js" } }, volatilePatterns: [] });
invalidateModules(["http://localhost/a.js"]);
createRequire("/app/main.js")("./x");
createPumpingRequire(new NsURL("file:///app/"), { deadlineSeconds: 5, pumpRunLoop: true });

// ns:url and the globals it backs.
const url = new NsURL("x", "file:///app/");
accepts<NsURLSearchParams>(url.searchParams);
accepts<string>(fileURLToPath(pathToFileURL("/app/x.js")));
accepts<string | null>(new URL("http://example.com/?a=1").searchParams.get("a"));
accepts<NsURL>(new URL("http://example.com/"));

// ns:util
accepts<string>(inspect({ a: 1 }, { depth: 1 }) + format("%d", 1));
accepts<Uint8Array>(new TextEncoder().encode("x"));
accepts<string>(new TextDecoder("utf-8", { fatal: true }).decode(new Uint8Array()));

// ns:worker_threads and the global Worker.
const worker = new NsWorker("./worker.js", { resourceLimits: { maxOldGenerationSizeMb: 64, jsDispatchTableSizeMb: 16 } });
worker.addEventListener("message", (event) => accepts<WorkerMessageEvent>(event));
worker.onerror = (event) => accepts<WorkerErrorEvent>(event);
new Worker("./worker.js", { resourceLimits: null });

export { Plain, Named, Positional, forged };
