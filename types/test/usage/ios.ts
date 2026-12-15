// The iOS augmentations on top of the shared contract.
import { Args, NativeClass, Pointer, initializer, types } from "ns:interop";
import { namespace, resolve } from "ns:native";
import { adopt, bufferFromData, types as objcTypes } from "ns:interop/ios";
import { findLeakCycles, getConfig, getExternalSize, getWrapperClassCounts, getWrapperLifetimeStats, prepareHeapSnapshot, setConfig, setExternalSize } from "ns:runtime";
import { Worker as NsWorker } from "ns:worker_threads";
import { Equals, accepts, assert } from "./expect";

// The global interop holds the modules' own objects.
assert<Equals<typeof interop.Pointer, typeof Pointer>>();
assert<Equals<typeof interop.adopt, typeof adopt>>();
assert<Equals<typeof interop.bufferFromData, typeof bufferFromData>>();
assert<Equals<typeof interop.setExternalSize, typeof setExternalSize>>();
accepts<typeof types.int32>(interop.types.int32);
accepts<typeof objcTypes.id>(interop.types.id);
const globalPointer: interop.Pointer = interop.alloc(8);
interop.free(globalPointer);

declare class NSObjectStandIn {
  constructor(options?: Args<{}, { coder?: unknown }>);
}

@NativeClass({
  ios: {
    protocols: [],
    exposedMethods: {
      tapped: { returns: types.void, params: [types.int32, NSObjectStandIn] },
      title: { returns: objcTypes.id },
    },
  },
})
class Target extends NSObjectStandIn {
  tapped(_count: number, _sender: NSObjectStandIn | null) {}
  title() {
    return "t";
  }
}

// @ts-expect-error the class must implement what `ios.exposedMethods` declares
@NativeClass({ ios: { exposedMethods: { tapped: { returns: types.void } } } })
class Missing extends NSObjectStandIn {}

@NativeClass()
class Coded extends NSObjectStandIn {
  constructor(options: Args) {
    super(options);
    const selector = options[initializer.native]?.selector;
    assert<Equals<typeof selector, string | null | undefined>>();
  }
}

declare const data: import("ns:native/ios/Foundation").NSData;
accepts<ArrayBuffer>(bufferFromData(data));
// @ts-expect-error only Foundation's NSData
bufferFromData({});
accepts<Pointer>(adopt(new Pointer(0x1000)));

setConfig("releasedObjectPolicy", "throw");
assert<Equals<ReturnType<typeof getConfig<"releasedObjectPolicy">>, "report" | "throw">>();
// @ts-expect-error the value domain of an iOS key is checked
setConfig("wrapperLifetimeWarnings", "yes");
setExternalSize({}, 1024);
accepts<number>(getExternalSize({}));
accepts<number>(getWrapperLifetimeStats().promotions + getWrapperLifetimeStats().canaryStates);
accepts<number>(getWrapperClassCounts()["UIView"]!.strong);
accepts<string>(findLeakCycles({ strict: true }).cycles[0]!.path);
accepts<boolean>(prepareHeapSnapshot({ strict: true, timeoutMs: 5000 }).armed);
accepts<ReturnType<typeof getConfig<"wrapperLifetimeMode">>>("rooted");

new NsWorker("./w.js", { ios: { priority: "utility" }, resourceLimits: { maxOldGenerationSizeMb: 32 } });
new Worker("./w.js", { iosPriority: "background" });
// @ts-expect-error not an Apple QoS class
new Worker("./w.js", { ios: { priority: "lowest" } });

export { Target, Missing, Coded };

const iosPriority: import("ns:worker_threads").WorkerIosPriority = "utility";
void iosPriority;
// @ts-expect-error only the platform-named priority type exists
type Unprefixed = import("ns:worker_threads").WorkerPriority;

// Apple platform segments read as `ios`.
const AliasedView = resolve("ns:native/macos/UIKit/NativeView");
const IosView = resolve("ns:native/ios/UIKit/NativeView");
assert<Equals<typeof AliasedView, typeof IosView>>();
assert<Equals<unknown extends typeof IosView ? true : false, false>>();
const aliasedNamespace = namespace("ns:native/visionos/UIKit");
const iosNamespace = namespace("ns:native/ios/UIKit");
assert<Equals<typeof aliasedNamespace, typeof iosNamespace>>();

// Args without initializer tokens still goes on to a base that takes them.
declare class FrameRect {
  private readonly frameRectBrand: void;
}
declare class ViewStandIn {
  constructor(options: Args<{}, ViewStandIn.Initializers>);
  constructor();
}
declare namespace ViewStandIn {
  type Initializers = { frame: FrameRect } | { coder: object };
}
@NativeClass()
class OwnedView extends ViewStandIn {
  owner?: string;
  constructor(options: Args<{ owner: string }>) {
    super(options);
    if (!options[initializer.native]) this.owner = options.owner;
  }
}
@NativeClass()
class FramedView extends ViewStandIn {
  constructor(options: Args<{ owner: string }, ViewStandIn.Initializers>) {
    super(options);
  }
}
new OwnedView({ owner: "me" });
// @ts-expect-error OwnedView declares no initializer tokens
new OwnedView({ owner: "me", [initializer.args]: { frame: new FrameRect() } });
new FramedView({ owner: "me", [initializer.args]: { frame: new FrameRect() } });
// @ts-expect-error not one of the base's initializers
new FramedView({ owner: "me", [initializer.args]: { size: 1 } });
