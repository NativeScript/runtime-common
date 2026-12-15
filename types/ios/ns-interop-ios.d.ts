declare module "ns:interop/ios" {
  import type { AdoptedPointer, Pointer, Type } from "ns:interop";

  /** Foundation's NSData, from the iOS SDK typings. */
  type NSDataInstance = import("ns:native/ios/Foundation").NSData;

  /**
   * Makes `ptr` own the memory it points to, so it is freed when the pointer
   * is collected. Returns `ptr` itself.
   */
  export function adopt(ptr: Pointer): AdoptedPointer;

  /**
   * An ArrayBuffer over the bytes of `data`, without copying them. The
   * buffer keeps `data` alive for as long as it is reachable.
   */
  export function bufferFromData(data: NSDataInstance): ArrayBuffer;

  /** The Objective-C types, frozen. */
  export const types: Readonly<{
    id: Type<any>;
    class: Type<any>;
    selector: Type<string>;
    protocol: Type<any>;
    unichar: Type<string>;
    /** Pointer-sized, with `void`'s encoding. */
    noop: Type<void>;
  }>;
}

declare module "ns:interop" {
  export interface NativeInit {
    /**
     * The initializer Objective-C called, or `null` when the object reached
     * JS already initialized and its constructor runs on that first use.
     */
    readonly selector?: string | null;
  }

  export interface NativeClassPlatformOptions {
    /** Options for the Apple platforms (iOS, visionOS, macOS). */
    ios?: {
      /**
       * Protocols the class adopts, added to those it inherits. Replaces the
       * deprecated `static ObjCProtocols`, which is ignored when this is set.
       */
      protocols?: readonly object[];
      /**
       * Methods to expose to Objective-C with explicit types, for selectors
       * no adopted protocol or base class declares. Replaces the deprecated
       * `static ObjCExposedMethods`, which is ignored when this is set. Each
       * key is both the selector and the name of the method implementing it,
       * and the decorated class must implement it with the declared types: an
       * `interop.types` entry stands for its value type, a class or protocol
       * for its instances.
       */
      exposedMethods?: {
        readonly [selector: string]: {
          readonly returns: Type<any> | object;
          readonly params?: readonly (Type<any> | object)[];
        };
      };
    };
  }

  export interface NativeClassMembers<O> {
    ios: O extends { readonly ios?: { readonly exposedMethods?: infer M } }
      ? ExposedMethods<M>
      : unknown;
  }

  /**
   * The methods an `ios.exposedMethods` object declares. Only literal keys
   * are required: options typed as the broad `NativeClassOptions` name none.
   */
  type ExposedMethods<M> = {
    [Selector in keyof M as string extends Selector ? never : Selector]: (
      ...args: M[Selector] extends { readonly params: infer P extends readonly unknown[] }
        ? { -readonly [I in keyof P]: ExposedValue<P[I]> }
        : []
    ) => M[Selector] extends { readonly returns: infer R } ? ExposedValue<R, null> : void;
  };

  /**
   * The JS value of a native type: an `interop.types` entry, a class or a
   * protocol. `Type` is tested first: as a callable, it has a `prototype`.
   */
  type ExposedValue<T, Nil = never> =
    T extends Type<infer V> ? V : T extends { prototype: infer Instance } ? Instance | Nil : any;

  // Only what is marked `export` above is exported.
  export {};
}

declare module "ns:interop/visionos" {
  export * from "ns:interop/ios";
}

declare module "ns:interop/macos" {
  export * from "ns:interop/ios";
}

// The iOS global `interop`'s other members. Its `types` is one object holding
// both modules' types.
declare namespace interop {
  var Reference: typeof import("ns:interop").Reference;
  var Pointer: typeof import("ns:interop").Pointer;
  var FunctionReference: typeof import("ns:interop").FunctionReference;
  var stringFromCString: typeof import("ns:interop").stringFromCString;
  var handleof: typeof import("ns:interop").handleof;
  var alloc: typeof import("ns:interop").alloc;
  var free: typeof import("ns:interop").free;
  var sizeof: typeof import("ns:interop").sizeof;
  var bufferFromData: typeof import("ns:interop/ios").bufferFromData;
  var adopt: typeof import("ns:interop/ios").adopt;
  var setExternalSize: typeof import("ns:runtime").setExternalSize;
  var getExternalSize: typeof import("ns:runtime").getExternalSize;
  var types: typeof import("ns:interop").types & typeof import("ns:interop/ios").types;
}
