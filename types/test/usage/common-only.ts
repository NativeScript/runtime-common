// Platform members are absent until a platform's typings add them.
import { NativeClass } from "ns:interop";
import { namespace, resolve } from "ns:native";
import { getConfig, prepareHeapSnapshot } from "ns:runtime";
import { Worker as NsWorker } from "ns:worker_threads";
import { Equals, assert } from "./expect";

declare class Base {
  constructor(options?: object);
}

// @ts-expect-error `ios` comes from the iOS typings
NativeClass({ ios: { protocols: [] } })(class extends Base {});

// @ts-expect-error `android` comes from the Android typings
NativeClass({ android: { interfaces: [] } })(class extends Base {});

// @ts-expect-error `ios` comes from the iOS typings
new NsWorker("./w.js", { ios: { priority: "utility" } });

// @ts-expect-error the global constructor takes the same options
new Worker("./w.js", { android: { priority: "background" } });

// @ts-expect-error an unregistered key reads as unknown
const policy: "report" | "throw" = getConfig("releasedObjectPolicy");

// @ts-expect-error iOS-only export
import("ns:runtime").then((m) => m.setExternalSize);

// @ts-expect-error `strict` comes from the iOS typings
prepareHeapSnapshot({ strict: true });

// @ts-expect-error the Java counts come from the Android typings
prepareHeapSnapshot().javaNodes;

// @ts-expect-error the platform helper modules come from the platform typings
import("ns:interop/ios");
// @ts-expect-error the platform helper modules come from the platform typings
import("ns:interop/android");

assert<Equals<ReturnType<typeof getConfig<"wrapperLifetimeMode">>, "resurrecting" | "canary">>();

export { policy };

// No platform aliases.
const unaliased = resolve("ns:native/macos/UIKit/NativeView");
assert<Equals<typeof unaliased, unknown>>();
const unaliasedNamespace = namespace("ns:native/visionos/UIKit");
assert<Equals<typeof unaliasedNamespace, Readonly<Record<string, unknown>>>>();
