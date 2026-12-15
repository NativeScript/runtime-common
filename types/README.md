# @nativescript/runtime-types

TypeScript declarations of the `ns:` builtin modules that every NativeScript
runtime shares:

| module | what it is |
|---|---|
| `ns:interop` | the FFI (`Pointer`, `Reference`, `FunctionReference`, `StructType`, `Unmanaged`, `alloc`, `free`, `sizeof`, `handleof`, `stringFromCString`, the C `types`) and native classes (`NativeClass`, `initializer`, `Args`, `NativeInit`, `NativeBornOptions`, `NativeClassOptions`), plus the global `NativeClass` alias and the global `interop` |
| `ns:native` | `namespace`, `resolve` and `tryResolve` over `ns:native/<platform>/<namespace>` specifiers, typed through the `NativeModules` registry |
| `ns:runtime` | `setConfig`/`getConfig`, `escapeException`, wrapper lifetime diagnostics |
| `ns:module` | loader policy and `createRequire`/`createPumpingRequire` |
| `ns:url` | `URL`, `URLSearchParams`, `fileURLToPath`, `pathToFileURL`, and the global `URL`/`URLSearchParams` |
| `ns:util` | `inspect`, `format`, `TextEncoder`, `TextDecoder` |
| `ns:worker_threads` | `Worker` and its options, and the global `Worker` |

The contract follows NativeScript/rfcs#58 and rfcs#56 and each runtime's
`docs/ns-builtin-modules.md`. A runtime registers every module but exports
only the members it supports; a member a platform lacks is absent at run time,
never present-but-throwing, so portable code feature-checks
(`"Pointer" in interop`). Android's `ns:interop` has no FFI yet, for instance.

The shared declarations (`@nativescript/runtime-types`) never name a platform.
Each platform's members (the `ios:` options of `NativeClass` and `Worker`,
`ns:interop/ios`, iOS-only `ns:runtime` keys) merge into them from that
platform's entry point, `@nativescript/runtime-types/ios` or
`@nativescript/runtime-types/android`, and SDK typings add the
`ns:native/<platform>/...` modules.

Requires TypeScript 5.4 or later.

## Using it

`ns:` is not a resolvable package specifier, so the declarations are ambient:
they apply program-wide once the package is in the TypeScript program.
Include the entry point of the platform the program targets, which brings in
the shared declarations too:

```ts
/// <reference types="@nativescript/runtime-types/ios" />
```

or list it in `tsconfig.json`:

```json
{ "include": ["src", "node_modules/@nativescript/runtime-types/ios/index.d.ts"] }
```

Platform-neutral code (a plugin's shared sources, for instance) references
`@nativescript/runtime-types` alone. A program may include several platforms'
entry points; their options then type-check together.

The iOS entry point names Foundation's `NSData`
(`import("ns:native/ios/Foundation")`), so an iOS program also includes the iOS
SDK typings. The runtime packages (`@nativescript/ios`,
`@nativescript/android`) are not a source of types: a type-check should not
need them installed.

## The global `interop`

The runtimes keep a global `interop` so existing code keeps working. Every
member is the module's own object, so its declaration is the module's:
`escapeException` and `initializer` on every runtime, and on iOS the FFI
members, `adopt`, `bufferFromData`, `setExternalSize`, `getExternalSize` and
one `types` object holding both modules' types. The `interop` namespace also
names the modules' types (`interop.Pointer`, `interop.Reference<T>`,
`interop.Args<T, I>`), which the SDK typings' global form uses. New code should
import from the modules.

The Android entry point also declares `androidNative.Array<T>`, the global
form's old name for `JavaArray<T>`, deprecated.

## One copy per program

Each `declare module "ns:..."` block is global to the program, so a second
copy of this package (two versions in `node_modules`, or a package that
vendors the files) declares every export twice and the program fails to
compile. Packages that build on these declarations therefore:

- list `@nativescript/runtime-types` in `peerDependencies`, never in
  `dependencies`, so the app installs exactly one copy;
- reference the declarations (`/// <reference types="@nativescript/runtime-types" />`
  or `import type * as interop from "ns:interop"`) and never redeclare a
  module's values;
- add their own members only by merging into the interfaces below, from a
  script file (no top-level `import` or `export`), so the blocks merge into
  these declarations instead of becoming separate modules.

The layering:

1. `@nativescript/runtime-types`: the shared `ns:*` contract, the global
   aliases and the extension points. It names no platform, so a new platform
   needs no change here.
2. `@nativescript/runtime-types/ios`, `@nativescript/runtime-types/android`:
   each platform's augmentations.
3. `@nativescript/types-ios`, `@nativescript/types-android`: the generated
   `ns:native/<platform>/*` modules, which `import type * as interop from "ns:interop"`
   and register themselves in `NativeModules`, with this package as a peer
   dependency.

The platform entry points are expected to move into the SDK typings of their
platform (layer 3), so that every platform, including ones added later, ships
its augmentations alongside its SDK typings and this package holds only the
shared contract.

## Extension points

A platform's typings merge into these interfaces. Each platform adds its own
key, so a program sees the options of exactly the platforms it includes, and
cross-platform code can pass every platform's options together.

| interface | module | what a platform adds |
|---|---|---|
| `NativeClassPlatformOptions` | `ns:interop` | its key of the `NativeClass` options |
| `NativeClassMembers<O>` | `ns:interop` | the instance members its options `O` require, under the same key |
| `NativeInit` | `ns:interop` | the field naming the native call that created the object, optional |
| `NativeModules` | `ns:native` | one entry per native namespace, keyed by its specifier |
| `NativePlatformAliases` | `ns:native` | platform segments it reads as another platform's (`<alias>: "<platform>"`) |
| `RuntimeConfig` | `ns:runtime` | its config keys and their value domains |
| `WrapperLifetimeModes` | `ns:runtime` | wrapper lifetime modes only it has |
| `WrapperLifetimeStats`, `WrapperClassCounts` | `ns:runtime` | the counters only it keeps |
| `WorkerOptions` | `ns:worker_threads`, and the global one | its key of the `Worker` options |

The iOS runtime's additions to `ns:interop`, for example:

```ts
// ns-interop-ios.d.ts: a script, no top-level import or export.
declare module "ns:interop" {
  export interface NativeInit {
    /** The initializer Objective-C called. */
    readonly selector?: string | null;
  }

  export interface NativeClassPlatformOptions {
    ios?: {
      protocols?: readonly object[];
      exposedMethods?: {
        readonly [selector: string]: {
          readonly returns: Type<any> | object;
          readonly params?: readonly (Type<any> | object)[];
        };
      };
    };
  }

  export interface NativeClassMembers<O> {
    // The methods `ios.exposedMethods` declares become required members of
    // the decorated class.
    ios: O extends { readonly ios?: { readonly exposedMethods?: infer M } }
      ? ExposedMethods<M>
      : unknown;
  }

  export {};
}
```

so that

```ts
import { NativeClass, types } from "ns:interop";

@NativeClass({ ios: { exposedMethods: { tapped: { returns: types.void } } } })
class Target extends NSObject {
  tapped() {} // required by the options
}
```

and SDK typings register a namespace with

```ts
declare module "ns:native" {
  interface NativeModules {
    "ns:native/ios/UIKit": typeof import("ns:native/ios/UIKit");
  }
}
```

`ios/` and `android/` hold the full augmentations.

## Tests

```sh
npm ci
npm test
```

`npm test` type-checks the declarations, with `strict` and without
`skipLibCheck`, under the pinned TypeScript and under 5.4 (the minimum), in
five programs: the shared declarations alone, with the iOS entry point, with
the Android entry point, with both, and with both plus the DOM lib.
`common-only.ts` and `android-only.ts` assert what a program without the other
platforms must reject. The iOS
programs include `test/stubs/`, which stands in for the SDK typings' modules
the iOS entry point names. The usage files in
`test/usage/` exercise the API; `@ts-expect-error` lines assert what must not
compile.

## Releasing

Releases publish from GitHub Actions (`.github/workflows/types-release.yml`)
with npm trusted publishing (OIDC) and provenance; no npm token is stored.

1. Bump `version` in `types/package.json` and merge it to `main`.
2. Tag that commit `types-v<version>` and push the tag:

   ```sh
   git tag types-v9.2.0-alpha.0 <commit>
   git push origin types-v9.2.0-alpha.0
   ```

   The workflow checks that the tag matches `types/package.json`, runs the
   type-check, and publishes from `types/`. A prerelease goes to the dist-tag
   its first identifier names, as the runtime packages do (`9.2.0-alpha.0` to
   `alpha`, `9.2.0-rc.1` to `rc`), or to `next` when that identifier is not a
   name (`9.2.0-0`); only a release moves `latest`.

The workflow can also be started by hand (`workflow_dispatch`) on a ref; its
`version` input must equal the version in that ref's `types/package.json`.

### One-time setup

npm configures trusted publishing per package, and only for a package that
already exists on the registry, so the first version has to be published
another way.

1. **First publish.** Either:
   - a member of the `nativescript` npm organization with publish rights runs,
     from a clean checkout of the release commit,
     `cd types && npm publish --access public` (no `--provenance`: provenance
     needs CI); or
   - store a granular npm token that can publish under `@nativescript` as the
     repository secret `NPM_PUBLISH_TOKEN`, set the repository variable
     `USE_NPM_TOKEN` to `true`, and push the `types-v0.1.0` tag. The workflow
     then publishes with the token, with provenance.
2. **Trusted publisher.** On npmjs.com, open the package
   (`@nativescript/runtime-types` → Settings → Trusted publishing), choose
   GitHub Actions, and enter:
   - Organization or user: `NativeScript`
   - Repository: `runtime-common`
   - Workflow filename: `types-release.yml`
   - Environment name: `npm-publish`
   - Allowed actions: allow `npm publish`

   A new trusted publisher expires unless a publish through it succeeds
   within two days, so add it shortly before the next release.
3. **GitHub environment.** Create the `npm-publish` environment in
   NativeScript/runtime-common (Settings → Environments), ideally with required
   reviewers and deployment refs limited to `types-v*` tags (and `main`, if
   releases should also start by hand).
4. **Lock it down.** Once a release has gone through OIDC, delete the
   `NPM_PUBLISH_TOKEN` secret and the `USE_NPM_TOKEN` variable (or set it to
   anything but `true`), and in the package's Settings → Publishing access
   choose "Require two-factor authentication and disallow tokens", which
   trusted publishing is not affected by.
