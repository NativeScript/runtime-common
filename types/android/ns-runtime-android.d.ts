// Android's additions to `ns:runtime`: the counters and exports only the
// Android runtime has. A script, so the block merges into the shared
// declarations instead of replacing them.

declare module "ns:runtime" {
  export interface WrapperLifetimeStats {
    /** Java objects held weakly because their wrapper was collected. */
    weakened: number;
    /** `"canary"` only: calls the weak collections make into the runtime. */
    weakCollectionNativeCalls: number;
    /** `"canary"` only: of `canaryInterceptedWrites`, rewrites of a name the handler knew to be a plain data property of the state, mirrored with one store. */
    canaryCachedWrites: number;
    /** `"canary"` only: of `canaryInterceptedWrites`, Java field writes the handler placed from an earlier write of the same name through an object with the same prototype. */
    canaryCachedFieldWrites: number;
    /** `"canary"` only: canaries built anew for a JS-extended instance whose previous canary died while Java kept the object. */
    canaryRebuilds: number;
  }

  export interface WrapperClassCounts {
    /** `"canary"` only: the class's live wrappers that are canaries. */
    canaries: number;
  }

  export interface PrepareHeapSnapshotResult {
    /** Java objects the snapshot will have. */
    javaNodes: number;
    /** Of those, the ones the runtime wraps. */
    wrapped: number;
    /** Of those, the ones Java's GC roots keep other than through the runtime's object table. */
    rooted: number;
    /** Of those, the ones marked as snapshot roots: as few as keep every rooted one reachable. */
    roots: number;
    /** Objects in the Java heap dump. */
    javaObjects: number;
    /** Size of the Java heap dump, deleted once parsed. */
    dumpBytes: number;
    /** Time spent preparing. */
    durationMs: number;
  }

  /** A cycle {@link findLeakCycles} found on Android. */
  export interface AndroidLeakCycle {
    /** The path's node labels from their smallest rotation, free of ids, to group repeats of one cycle. */
    signature: string;
    /** The labels along the path from the leaked Java object back to its own wrapper. */
    path: string[];
    /** The Java classes of the leaked objects on the path. */
    members: string[];
  }

  /**
   * What {@link findLeakCycles} returns on Android. Outside `"canary"` mode
   * only `mode`, `cycles` (empty), `leaked` and `leakedOutsideCycles` are set:
   * resurrection breaks these cycles, and no heap dump is taken.
   */
  export interface AndroidLeakCycleReport {
    mode: keyof WrapperLifetimeModes;
    cycles: AndroidLeakCycle[];
    /** Java objects the runtime holds for a live wrapper and nothing else reaches. */
    leaked: number;
    /** Leaked objects on no reported cycle. */
    leakedOutsideCycles: number;
    /** Whether a search limit cut the search short. */
    truncated?: boolean;
    /** The Java objects modeled. */
    probed?: number;
    jsNodes?: number;
    javaObjects?: number;
    dumpBytes?: number;
    durationMs?: number;
  }

  /**
   * Experimental and slow: joins a V8 heap snapshot and a Java heap dump to
   * find the JS ↔ Java cycles that keep objects alive under `"canary"`. It
   * suspends the process for the dump, so it takes seconds. Debug builds
   * only; release builds throw.
   */
  export function findLeakCycles(): AndroidLeakCycleReport;
}
