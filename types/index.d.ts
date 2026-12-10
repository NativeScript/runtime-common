// Type declarations for the `ns:` builtin modules every NativeScript runtime
// shares, one .d.ts per module, mirroring @types/node's layout and the "one
// module, one source file" rule of the runtimes' docs/ns-builtin-modules.md.
// The declared surfaces must stay in sync with those documents, whose tests
// assert the export sets at run time.
//
// `ns:` is not a resolvable package specifier, so these are ambient
// declarations: they apply program-wide once this file is in the TypeScript
// program. Pull it in with either
//
//   /// <reference types="@nativescript/runtime-types" />
//
// or a tsconfig entry:
//
//   { "include": ["node_modules/@nativescript/runtime-types/index.d.ts"] }
//
// These files are the single source of truth for the shared `ns:*` types.
// Runtime packages (@nativescript/ios, @nativescript/android) and SDK typings
// add their platform's members by merging into the interfaces declared here
// (NativeClassPlatformOptions, NativeClassMembers, NativeInit, NativeModules,
// RuntimeConfig, WorkerOptions, ...). They must never redeclare a module's
// values, and must take this package as a peerDependency rather than a
// dependency: ambient `declare module` blocks are program-wide, so two
// installed copies of this package declare every export twice and the
// program fails to compile.
//
// The `node:` compatibility shims (`node:util`, `node:module`, `node:url`) are
// deliberately not declared here: programs that include @types/node already
// have declarations for those specifiers, and a second one would clash with
// them. A shim exposing less than Node does is a runtime concern, documented
// in each runtime's docs/ns-builtin-modules.md, not something to restate in
// types that would then conflict.
//
// Requires TypeScript 5.4 or later (`const` type parameters, `NoInfer`).

/// <reference path="./ns-interop.d.ts" />
/// <reference path="./ns-module.d.ts" />
/// <reference path="./ns-native.d.ts" />
/// <reference path="./ns-runtime.d.ts" />
/// <reference path="./ns-url.d.ts" />
/// <reference path="./ns-util.d.ts" />
/// <reference path="./ns-worker-threads.d.ts" />
