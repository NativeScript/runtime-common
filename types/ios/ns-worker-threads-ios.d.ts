// iOS's additions to `ns:worker_threads`: the `ios` worker options. A script,
// so the blocks merge into the shared declarations instead of replacing them.

declare module "ns:worker_threads" {
  /**
   * The quality of service of a worker's thread, in Apple's terms. Omitting
   * it leaves the runtime's operation queue at its own default.
   */
  export type WorkerIosPriority =
    | "userInteractive"
    | "userInitiated"
    | "default"
    | "utility"
    | "background";

  /**
   * iOS-specific worker options. A non-object value throws a `TypeError`;
   * keys the runtime does not know are ignored.
   */
  export interface WorkerIosOptions {
    /**
     * A non-string or unrecognized name throws a `TypeError`. Wins over the
     * deprecated top-level `iosPriority` when both are given.
     */
    priority?: WorkerIosPriority;
  }

  export interface WorkerOptions {
    ios?: WorkerIosOptions | null;
    /** @deprecated Use `ios.priority`, which wins when both are given. */
    iosPriority?: WorkerIosPriority;
  }
}

// The same members on the script-level `WorkerOptions`, so the options
// type-check on the global constructor too.
interface WorkerOptions {
  ios?: import("ns:worker_threads").WorkerIosOptions | null;
  /** @deprecated Use `ios.priority`, which wins when both are given. */
  iosPriority?: import("ns:worker_threads").WorkerIosPriority;
}
