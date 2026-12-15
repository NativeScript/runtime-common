// What only an Android program sees.
import { findLeakCycles, getConfig, prepareHeapSnapshot } from "ns:runtime";
import { Equals, accepts, assert } from "./expect";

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
