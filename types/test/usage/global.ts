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

export { Decorated, Named, Called };
