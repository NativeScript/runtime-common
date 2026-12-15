// What only an Android program sees.
import { findLeakCycles, getConfig, prepareHeapSnapshot } from "ns:runtime";
import { JavaArray } from "ns:interop/android";
import { Equals, accepts, assert } from "./expect";

// Android's global interop has only the shared members.
// @ts-expect-error no FFI on Android's global interop
interop.alloc(8);
// @ts-expect-error no types on Android's global interop
interop.types;

declare const legacyArray: androidNative.Array<string>;
accepts<JavaArray<string>>(legacyArray);
accepts<string>(legacyArray[0]!);

assert<Equals<ReturnType<typeof getConfig<"wrapperLifetimeMode">>, "resurrecting" | "canary">>();

const report = findLeakCycles();
accepts<string[]>(report.cycles[0]!.path);
accepts<string[]>(report.cycles[0]!.members);
accepts<number | undefined>(report.durationMs);
// @ts-expect-error Android's probe takes no options
findLeakCycles({ strict: true });
// @ts-expect-error `strict` means nothing on Android
prepareHeapSnapshot({ strict: true });

// @ts-expect-error iOS-only export
import("ns:runtime").then((m) => m.setExternalSize);
// @ts-expect-error iOS-only module
import("ns:interop/ios");
