// iOS's additions to `ns:native`. A script, so the block merges into the
// shared declarations instead of replacing them.

declare module "ns:native" {
  /** One metadata serves every Apple target, so these segments read as `ios`. */
  interface NativePlatformAliases {
    visionos: "ios";
    macos: "ios";
  }
}
