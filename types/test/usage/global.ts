// The global NativeClass alias, without importing ns:interop.
declare class GlobalBase {
  constructor(options?: object);
}

@NativeClass
class Decorated extends GlobalBase {}

@NativeClass({ name: "NSGlobalNamed" })
class Named extends GlobalBase {}

const Called = NativeClass(class extends GlobalBase {});

// @ts-expect-error a native class's constructor must take the options object, not positional arguments
NativeClass(class extends GlobalBase { constructor(_title: string) { super(); } });

// The global interop: what every runtime's has, and the modules' types.
import type * as NsInterop from "ns:interop";
import type * as NsRuntime from "ns:runtime";
import { Equals, accepts, assert } from "./expect";

assert<Equals<typeof interop.escapeException, typeof NsRuntime.escapeException>>();
assert<Equals<typeof interop.initializer, typeof NsInterop.initializer>>();
assert<Equals<interop.Pointer, NsInterop.Pointer>>();
assert<Equals<interop.Reference<number>, NsInterop.Reference<number>>>();
assert<Equals<interop.Args<{ frame: number }>, NsInterop.Args<{ frame: number }>>>();

// The generated typings key their constructor options with it.
interface GeneratedOptions {
  readonly [interop.initializer.args]?: { frame: number };
}
accepts<GeneratedOptions>({ [interop.initializer.args]: { frame: 1 } });

export { Decorated, Named, Called };
