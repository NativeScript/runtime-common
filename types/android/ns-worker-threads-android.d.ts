// Android's additions to `ns:worker_threads`. A script, so the block merges into the
// shared declarations instead of replacing them.

declare module "ns:worker_threads" {
  /**
   * An `android.os.Process` thread priority: one of its `THREAD_PRIORITY_*`
   * constants by camelCase name, or a nice value. A number outside -20..19 is
   * clamped into it; `NaN` throws a `TypeError`. Lowering a thread's nice
   * value below 0 may need a privilege the app does not hold.
   */
  export type WorkerAndroidPriority =
    | "lowest"
    | "background"
    | "lessFavorable"
    | "default"
    | "moreFavorable"
    | "foreground"
    | "display"
    | "urgentDisplay"
    | "video"
    | "audio"
    | "urgentAudio"
    | number;

  /**
   * Android-specific worker options. A non-object value throws a
   * `TypeError`; keys the runtime does not know are ignored.
   */
  export interface WorkerAndroidOptions {
    /**
     * The worker thread's priority; `"background"` when omitted. A value
     * that is neither a known name nor a number throws a `TypeError`. Wins
     * over the deprecated top-level `androidPriority` when both are given.
     */
    priority?: WorkerAndroidPriority;
  }

  export interface WorkerOptions {
    android?: WorkerAndroidOptions | null;
    /** @deprecated Use `android.priority`, which wins when both are given. */
    androidPriority?: WorkerAndroidPriority;
  }
}

// The same members on the script-level `WorkerOptions`, which the iOS
// declarations and the DOM libs also merge into, so the options type-check on
// the global constructor too.
interface WorkerOptions {
  android?: import("ns:worker_threads").WorkerAndroidOptions | null;
  /** @deprecated Use `android.priority`, which wins when both are given. */
  androidPriority?: import("ns:worker_threads").WorkerAndroidPriority;
}
