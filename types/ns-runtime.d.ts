declare module "ns:runtime" {
  /**
   * The wrapper lifetime modes, one key each. A platform's typings add the
   * modes only that platform has.
   */
  export interface WrapperLifetimeModes {
    /**
     * The default: a collected wrapper whose object native code may still
     * hold is kept alive by its finalizer, so its JS properties survive.
     */
    resurrecting: true;
    /**
     * No resurrection. A wrapper dies with its JS references; the JS
     * properties of the wrappers `wrapperLifetimeScope` covers are kept on a
     * state object until the native object dies, and a wrapper built for the
     * object later gets them back.
     */
    canary: true;
  }

  /**
   * The config keys these types know about, mapped to their value domains.
   *
   * Keys are registered and validated natively, and each platform (or a
   * newer runtime version) may register keys not listed here — `setConfig`
   * and `getConfig` therefore accept any string key, falling back to
   * `unknown` for the value. A platform's own types merge its additional keys
   * into this interface via declaration merging.
   */
  export interface RuntimeConfig {
    /**
     * The enabled debug-trace categories, as a comma-separated list — the
     * whole set is replaced on every write, so `""` disables tracing.
     * `getConfig` returns the canonical list of what is currently on.
     * Unknown names are ignored with one warning line.
     *
     * Also settable before boot through the `NS_DEBUG` environment variable.
     * Available in release builds too. Process-wide; main-isolate writes only.
     */
    debug: string;
    /**
     * How native object wrappers live, from the app config
     * `"wrapperLifetime": { "mode": ... }`: one of {@link WrapperLifetimeModes}.
     * Read-only: `setConfig` throws. Each runtime's docs/ns-builtin-modules.md
     * details its modes.
     */
    wrapperLifetimeMode: keyof WrapperLifetimeModes;
    /**
     * Which wrappers the modes other than `"resurrecting"` keep JS properties
     * for, from the app config `"wrapperLifetime": { "scope": ... }`.
     * Read-only: `setConfig` throws.
     *
     * - `"extended"` (default): instances of JS-extended classes.
     * - `"all"`: every native object wrapper.
     */
    wrapperLifetimeScope: "extended" | "all";
  }

  /**
   * Wrapper lifetime counters for the calling isolate, maintained in every
   * build. Each platform's typings add the counters only it keeps; what a
   * counter counts follows the platform's wrapper machinery, as its
   * docs/ns-builtin-modules.md describes.
   */
  export interface WrapperLifetimeStats {
    /** Finalizer passes that kept a collected wrapper alive because native code may still hold its object. */
    resurrections: number;
    /** Collected wrappers the runtime released along with its hold on their native object. */
    collected: number;
    /** Native objects released through `__releaseNativeCounterpart`. */
    releasedExplicitly: number;
    /** Uses of a wrapper whose native object was already released or collected. */
    releasedAccesses: number;
    /** `"canary"` only: state objects created to hold native objects' JS properties. */
    canaryStates: number;
    /** `"canary"` only: state objects let go of because their native object died. */
    canaryNativeDeaths: number;
    /** `"canary"` only: writes to canaries the runtime's write handler saw. */
    canaryInterceptedWrites: number;
  }

  /**
   * Live native object wrappers of one class in the calling isolate. Each
   * platform's typings add the counts only it keeps.
   */
  export interface WrapperClassCounts {
    /** Live JS wrappers of the class's objects. */
    wrappers: number;
    /** `"canary"` only: native objects whose JS properties live on a state object. */
    states: number;
  }

  /**
   * Options of {@link prepareHeapSnapshot}. Each platform's typings add the
   * options only it reads.
   */
  export interface PrepareHeapSnapshotOptions {
    /** Disarms if no heap snapshot is taken within this many milliseconds. Default 30000. */
    timeoutMs?: number;
  }

  /**
   * What {@link prepareHeapSnapshot} returns. Each platform's typings add what
   * only it reports.
   */
  export interface PrepareHeapSnapshotResult {
    /** Whether the next heap snapshot gets the native graph. */
    armed: boolean;
  }

  /**
   * Sets a runtime config key.
   *
   * Throws `TypeError` on an unknown key, an invalid value, a read-only key,
   * or — for process-wide keys — when called from a worker isolate.
   * Remote-module security (`security.allowRemoteModules`,
   * `security.remoteModuleAllowlist`) is not a runtime config key: it is read
   * from the app config and cannot be changed here.
   */
  export function setConfig<K extends keyof RuntimeConfig | (string & {})>(
    key: K,
    value: K extends keyof RuntimeConfig ? RuntimeConfig[K] : unknown
  ): void;

  /**
   * Returns the current value of a config key. Readable from any isolate.
   *
   * Throws `TypeError` on an unknown key.
   */
  export function getConfig<K extends keyof RuntimeConfig | (string & {})>(
    key: K
  ): K extends keyof RuntimeConfig ? RuntimeConfig[K] : unknown;

  /**
   * Marks `error` to cross the next JS-to-native boundary as a native
   * exception instead of being reported in JS: `throw escapeException(e)`
   * inside a native callback reaches the native caller's handler, with the
   * original native exception when `e` carries one. Returns an `Error` (message and stack
   * copied), so the throw also behaves normally in pure-JS paths. An
   * already-escaped value is returned unchanged; calling with no argument
   * throws `TypeError`.
   */
  export function escapeException(error: unknown): Error;

  /** Wrapper lifetime counters for the calling isolate; a fresh object on every call. */
  export function getWrapperLifetimeStats(): WrapperLifetimeStats;

  /**
   * Live wrappers per native class name in the calling isolate.
   *
   * @throws {Error} Where the runtime's leak diagnostics are not built in
   * (see the platform's docs/ns-builtin-modules.md).
   */
  export function getWrapperClassCounts(): Record<string, WrapperClassCounts>;

  /**
   * Experimental and slow: gives the next heap snapshot anyone takes of the
   * calling isolate (in practice DevTools' "Take heap snapshot", after
   * `Runtime.evaluate` of this call) the native objects the wrapped ones
   * reach and the references between them, which the platform's
   * docs/ns-builtin-modules.md describes. The slow part runs now: collections
   * and the native heap walk or dump. One snapshot uses the arming, or none
   * once `timeoutMs` has passed; calling again re-arms with the new options.
   * `findLeakCycles`' own snapshot neither uses nor disarms it. V8's object
   * ids are kept, so DevTools can compare snapshots.
   *
   * @throws {Error} Where the runtime's leak diagnostics are not available:
   * on iOS when the app does not embed `NativeScriptLeakProbe.framework`, on
   * Android in release builds.
   * @throws {TypeError} When `options` is not an object or `timeoutMs` not a number.
   * @throws {RangeError} When `timeoutMs` is not positive and finite.
   */
  export function prepareHeapSnapshot(options?: PrepareHeapSnapshotOptions): PrepareHeapSnapshotResult;
}
