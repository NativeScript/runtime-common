// iOS's additions to `ns:runtime`: the config keys, counters and exports only
// the iOS runtime registers. A script, so the block merges into the shared
// declarations instead of replacing them.

declare module "ns:runtime" {
  export interface WrapperLifetimeModes {
    /**
     * No resurrection. A wrapper in scope stays a strong root while something
     * other than the runtime holds its native object (its retain count says
     * so), and is weak otherwise.
     */
    rooted: true;
  }

  /**
   * Controls what happens when JS touches a wrapper whose native counterpart
   * has already been released:
   *
   * - `"report"` (default): the operation no-ops and a cancelable
   *   `releasednativeaccess` event fires on `globalThis`.
   * - `"throw"`: the touch throws a catchable `ReferenceError` synchronously,
   *   and no event fires.
   */
  export type ReleasedObjectPolicy = "report" | "throw";

  export interface RuntimeConfig {
    releasedObjectPolicy: ReleasedObjectPolicy;
    /**
     * Whether the runtime logs a warning (once per class) when JS properties
     * on a native object's wrapper are lost because the wrapper was garbage
     * collected while native code still owned the object.
     *
     * Defaults to on in debug builds and off otherwise; the app config key
     * `"wrapperLifetime": { "warnings": boolean }` overrides the default.
     * Process-wide; main-isolate writes only.
     */
    wrapperLifetimeWarnings: boolean;
    /**
     * From the app config `"wrapperLifetime": { "allowShadowingNativeMembers": ... }`,
     * `false` by default. Read-only: `setConfig` throws.
     *
     * In debug builds under the `"rooted"` and `"canary"` modes, assigning a
     * native instance method's name (or `toString`, or an NSArray's
     * `Symbol.iterator`, or a JS-extended class's method that native code
     * calls: an exposed method, a native override, a protocol implementation)
     * on a native object throws a `TypeError`, since native code never calls
     * a JS own property of a native object; `true` turns that off. Those members are then accessor pairs on their class's prototype.
     * Release builds and the `"resurrecting"` mode never throw.
     * Under `"canary"` with scope `"all"`, `true` also gives a plain (not
     * JS-extended) object's wrapper the mirroring handler JS-extended
     * instances' wrappers have, so JS properties over a name its prototype
     * chain has carry over to a new wrapper too, at the cost of a write
     * handler on every write.
     */
    wrapperLifetimeAllowShadowingNativeMembers: boolean;
    /**
     * Whether assigning a native member's name on a native object throws (see
     * `wrapperLifetimeAllowShadowingNativeMembers`): `true` in debug builds
     * under the `"rooted"` and `"canary"` modes unless shadowing is allowed,
     * `false` otherwise. Fixed at startup. Read-only: `setConfig` throws.
     */
    wrapperLifetimeGuardsNativeMembers: boolean;
  }

  export interface WrapperLifetimeStats {
    /** Collected wrappers with JS properties whose object was still retained elsewhere. */
    stateLostCandidates: number;
    /** Candidates whose object was still alive a runloop turn later, once queued releases ran (warnings enabled only). */
    stateLostConfirmed: number;
    /** `"rooted"` only: weak wrappers made strong because native code retained their object. */
    promotions: number;
    /** `"rooted"` only: strong wrappers made weak because native code let go of their object. */
    demotions: number;
    /** `"rooted"` and `"canary"`: collected wrappers whose native object was queued for release. */
    queuedReleases: number;
    /** `"canary"` only: of `canaryInterceptedWrites`, native property writes whose setter the handler found from an earlier write of the same name through an object with the same prototype, without looking the name up along the prototype chain. */
    canaryCachedNativeWrites: number;
  }

  export interface WrapperClassCounts {
    /** `"rooted"` only: wrappers currently strong because native code owns their object. */
    strong: number;
  }

  export interface LeakCycleOptions {
    /**
     * Also report cycles through objects whose retain count is lower than the
     * references found to them (some found reference does not own), marked
     * `uncertain`. Off by default: such objects are treated as externally owned.
     * Every cycle the default run finds on the same heap is reported as well.
     */
    strict?: boolean;
    /** Class-name prefixes whose native objects the report details in `inspected`. */
    inspect?: string[];
  }

  export interface PrepareHeapSnapshotOptions {
    /**
     * As for {@link findLeakCycles}: native objects with fewer retains than
     * references found to them are not marked as roots.
     */
    strict?: boolean;
  }

  export interface LeakCycle {
    /**
     * The cycle rotated canonically, with addresses, V8 ids, element indices and
     * storage offsets removed: stable across runs.
     */
    signature: string;
    /** The cycle in the same rotation as `signature`, with those details kept. */
    path: string;
    /** Native objects on the cycle, and the objects of wrappers on it. */
    members: { className: string; address: string }[];
    /**
     * The cycle passes an object freed while the probe ran, or, in strict mode,
     * one whose retains the graph over-explains; `reasons` names each.
     */
    uncertain: boolean;
    reasons: string[];
  }

  export interface LeakCycleReport {
    mode: keyof WrapperLifetimeModes;
    scope: "extended" | "all";
    strict: boolean;
    cycles: LeakCycle[];
    /** Native objects in the graph: wrapped ones, ones with state, and what they own. */
    nativeObjects: number;
    /** Native objects whose retain count is lower than the references found to them. */
    uncertainNativeObjects: number;
    /**
     * Native objects freed (or freed and replaced) by other threads while the
     * probe ran. They keep the references found before they changed, are never
     * treated as owned from outside, and a cycle through one is marked
     * `uncertain`.
     */
    changedNativeObjects: number;
    /** Up to 50 of them, with the reference that led to each. */
    changed: { className: string; address: string; seed: boolean; depth: number; foundFrom: string }[];
    /** The native graph hit its 200,000-object limit; cycles past it are not seen. */
    truncated: boolean;
    /** Where the walk stopped short; cycles past these limits are not seen. */
    cutOffs: {
      /** Native objects 8 references from a wrapped one, not expanded. */
      depth: number;
      /** Storage blocks read only up to 64 KB, and one object's storage up to 256 KB in all. */
      storage: number;
      /** Cycles longer than 64 hops, not reported. */
      cycleLength: number;
    };
    /** Layouts read instead of scanned, as measured in this process. */
    calibrated: {
      /** `CALayer`'s unretained superlayer, and delegate when it has none, are skipped. */
      layer: boolean;
      /** Only the live range of an `NSMutableArray`'s storage is read. */
      mutableArray: boolean;
    };
    snapshotNodes: number;
    snapshotMs: number;
    analysisMs: number;
    inspected?: {
      className: string;
      address: string;
      seed: boolean;
      retainCount: number;
      /**
       * No retain count readable without messaging the class, or without the
       * object possibly being freed meanwhile: owned from outside.
       */
      retainCountUnknown: boolean;
      runtimeRetains: number;
      incoming: number;
      out: string;
      root: boolean;
      jsBlock: boolean;
      reached: boolean;
      reachedFrom: string;
    }[];
  }

  /**
   * Reports `bytes` of native memory held by `target` (a native object,
   * pointer, reference, block or function reference) to the garbage
   * collector, replacing any earlier size; `0` clears it. The charge is
   * returned when `target` is collected or released. Throws `TypeError` for
   * any other value and `RangeError` for a byte count outside `0`–`2^34`.
   */
  export function setExternalSize(target: object, bytes: number): void;

  /**
   * The size last reported for `target` through `setExternalSize` or by the
   * runtime itself, `0` when there is none.
   */
  export function getExternalSize(target: unknown): number;

  /**
   * Takes a heap snapshot of the calling isolate and reports JS <-> native
   * reference cycles that keep native objects alive: what the `"rooted"` and
   * `"canary"` wrapper lifetime modes leak, and JS blocks whose callback
   * reaches their owner in every mode. Slow (a full snapshot plus a native
   * object graph walk); meant for diagnostics, not production paths.
   *
   * What it cannot read counts as owned from outside, so those cycles are
   * missed rather than misreported: among others, the contents of
   * `NSHashTable`, `NSMapTable` and `NSPointerArray`. Before iOS 26, UIKit's
   * gesture environment retains every recognizer attached to a view, so a
   * cycle through a view's gesture recognizer is not reported, even when
   * strict (seen on iOS 18.5; iOS 26.3 reports it).
   *
   * @throws {Error} When the app does not embed `NativeScriptLeakProbe.framework`,
   * which app templates embed in debug builds only; list it in
   * `NS_SHIP_DEBUG_FRAMEWORKS` to ship it in other builds.
   */
  export function findLeakCycles(options?: LeakCycleOptions): LeakCycleReport;
}
