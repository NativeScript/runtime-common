// The call core's behavior against calls.h, as named cases that a host test
// and a runtime's test suite both run.
//
// `lib` is the library's namespace, `interop` the native-memory members of
// ns:interop. `t` has equal(actual, expected) by Object.is, throws(function,
// type, pattern), gc(), and resolve(name), ns:native's resolve() for a name in
// the library. A case may return a promise.
module.exports = function (lib, interop, t) {
  "use strict";
  const { Pointer, Reference, FunctionReference, types } = interop;
  const is64 = interop.sizeof(Pointer) === 8;
  const cases = {};

  cases["integers go through unchanged at their limits"] = () => {
    const limits = {
      int8: [-128, 127],
      uint8: [0, 255],
      int16: [-32768, 32767],
      uint16: [0, 65535],
      int32: [-2147483648, 2147483647],
      uint32: [0, 4294967295],
      int64: [-9007199254740991, 9007199254740991],
      uint64: [0, 9007199254740991],
      long: is64 ? [-9007199254740991, 9007199254740991] : [-2147483648, 2147483647],
      ulong: is64 ? [0, 9007199254740991] : [0, 4294967295],
    };
    for (const [type, values] of Object.entries(limits)) {
      for (const value of values) t.equal(lib["echo_" + type](value), value);
    }
  };

  cases["integers out of range are clamped, and NaN is 0"] = () => {
    t.equal(lib.echo_int8(1000), 127);
    t.equal(lib.echo_int8(-1000), -128);
    t.equal(lib.echo_uint8(-1), 0);
    t.equal(lib.echo_uint32(Infinity), 4294967295);
    t.equal(lib.echo_int32(-Infinity), -2147483648);
    t.equal(lib.echo_int32(NaN), 0);
    t.equal(lib.echo_int32(-1.9), -1);
    t.equal(lib.echo_uint64(-5n), 0);
    t.equal(lib.echo_int32(2n ** 70n), 2147483647);
    t.equal(lib.echo_int8(-(2n ** 70n)), -128);
    t.equal(lib.echo_int64(2 ** 63), 2n ** 63n - 1n);
    t.equal(lib.echo_uint64(2 ** 64), 2n ** 64n - 1n);
  };

  cases["64-bit integers a number can't hold are bigints"] = () => {
    t.equal(lib.echo_int64(2n ** 53n), 2n ** 53n);
    t.equal(lib.echo_int64(-(2n ** 63n)), -(2n ** 63n));
    t.equal(lib.echo_uint64(2n ** 64n - 1n), 2n ** 64n - 1n);
    t.equal(lib.echo_uint64(5n), 5);
    t.equal(lib.CALLS_BIG, 2n ** 64n - 1n);
  };

  cases["other scalars"] = () => {
    t.equal(lib.echo_bool(true), true);
    t.equal(lib.echo_bool(false), false);
    t.equal(lib.echo_bool(2), true);
    t.equal(lib.echo_bool(0), false);
    t.equal(lib.echo_double(0.1), 0.1);
    t.equal(lib.echo_double(-0), -0);
    t.equal(lib.echo_double(NaN), NaN);
    t.equal(lib.echo_float(0.1), Math.fround(0.1));
    t.equal(lib.echo_int32(true), 1);
    t.equal(lib.echo_int32(new Number(5)), 5);
    t.equal(lib.echo_color(lib.color.BLUE), 6);
  };

  cases["arguments of every class and width, past the registers"] = () => {
    const a = [-1, 2.5, -3, 4.5, 5, 6.5, -7, 8.5, 9, 10, 11.5, -12, 13.5, 14, 15.5, true, 17, 18.5];
    t.equal(
      lib.weigh(...a),
      a.reduce((sum, value, i) => sum + Number(value) * (i + 1), 0)
    );
  };

  cases["missing arguments are zero and extra ones are ignored"] = () => {
    t.equal(lib.echo_int32(), 0);
    t.equal(lib.echo_int32(null), 0);
    t.equal(lib.echo_int32(1, 2, 3), 1);
    t.equal(lib.first_byte(), -1);
    t.equal(lib.echo_pointer(undefined), null);
  };

  cases["a wrong argument is named in the error"] = () => {
    t.throws(() => lib.echo_int32("5"), TypeError, /^echo_int32: argument 1: expected a number, got a string$/);
    t.throws(() => lib.echo_double(5n), TypeError, /expected a number, got a bigint/);
    t.throws(() => lib.are_equal("a", 5), TypeError, /^are_equal: argument 2: expected a string or a pointer, got a number$/);
    t.throws(() => lib.fill({}, 0, 0), TypeError, /argument 1: .*got an object/);
    t.throws(() => lib.sum([1, 2], 2), TypeError, /got an array/);
    t.throws(() => lib.echo_int32(Symbol()), TypeError, /got a symbol/);
    t.throws(() => lib.apply({}, 1, 2), TypeError, /expected a function/);
  };

  cases["functions have a name and a length and are no constructors"] = () => {
    t.equal(typeof lib.apply, "function");
    t.equal(lib.apply.name, "apply");
    t.equal(lib.apply.length, 3);
    t.throws(() => new lib.apply(), TypeError);
  };

  cases["strings"] = () => {
    t.equal(lib.string_length("héllo €😀"), 14);
    t.equal(lib.string_length(""), 0);
    t.equal(lib.string_length("x".repeat(100000)), 100000);
    t.equal(lib.are_equal("same".repeat(100), "same".repeat(100)), true);
    t.equal(lib.are_equal("one", "two"), false);
    t.equal(lib.string_length("\ud800"), 3);
    const greeting = lib.greet("Zoë");
    t.equal(greeting instanceof Reference, true);
    t.equal(interop.stringFromCString(greeting), "Hello, Zoë");
    t.equal(interop.stringFromCString(greeting, 5), "Hello");
    t.equal(greeting[0], 72);
    t.equal(lib.no_string(), null);
    t.throws(() => interop.stringFromCString(null), TypeError);
    t.throws(() => interop.stringFromCString(new Pointer()), TypeError, /null/);
    t.throws(() => interop.stringFromCString(greeting, -1), RangeError);
  };

  cases["char* also takes memory"] = () => {
    const bytes = new Uint8Array([104, 105, 0]);
    t.equal(lib.string_length(bytes), 2);
    t.equal(lib.string_length(bytes.buffer), 2);
    t.equal(lib.string_length(bytes.subarray(1)), 1);
    t.equal(lib.string_length(interop.handleof(bytes)), 2);
    t.equal(lib.are_equal(lib.greet("x"), "Hello, x"), true);
  };

  cases["out parameters"] = () => {
    const untyped = new Reference();
    lib.store_int(untyped);
    t.equal(untyped.value, 42);
    t.equal(interop.handleof(untyped) instanceof Pointer, true);
    const typed = new Reference(types.double, 1);
    lib.store_double(typed);
    t.equal(typed.value, 2.5);
    const text = new Reference();
    lib.store_string(text);
    t.equal(interop.stringFromCString(text.value), "stored");
    const array = new Int32Array(2);
    lib.store_int(array.subarray(1));
    t.equal(array.join(), "0,42");
    t.throws(() => lib.store_int(new Reference(types.double, 1)), TypeError, /8 bytes.*4/);
    t.throws(() => lib.store_int(new Reference("text")), TypeError, /store_int: argument 1: expected a number/);
  };

  cases["opaque handles"] = () => {
    const out = new Reference();
    t.equal(lib.open_handle("database", out), 0);
    const handle = out.value;
    t.equal(handle instanceof Pointer, true);
    t.equal(out.value, handle);
    t.equal(interop.stringFromCString(lib.handle_name(handle)), "database");
    t.equal(lib.close_handle(handle), 0);
  };

  cases["a string kept in a reference"] = () => {
    const text = new Reference("zebra");
    t.equal(lib.string_through(text), 122);
    text.value = "apple";
    t.gc();
    t.equal(lib.string_through(text), 97);
    text.value = null;
    t.equal(lib.string_through(text), -1);
  };

  cases["memory that a pointer read from a reference points to"] = () => {
    const read = () => {
      const text = new Reference(interop.alloc(16));
      t.equal(lib.string_through(text), 0);
      return text.value;
    };
    const values = [];
    for (let i = 0; i < 50; i++) values.push(read());
    t.gc();
    for (const value of values) {
      value[0] = 90;
      t.equal(value[0], 90);
    }
  };

  cases["memory arguments"] = () => {
    const values = new Int32Array([1, 2, 3, 4]);
    t.equal(lib.sum(values, 4), 10);
    t.equal(lib.sum(values.subarray(2), 2), 7);
    t.equal(lib.sum_four(values), 10);
    const memory = interop.alloc(16);
    const ints = new Reference(types.int32, memory);
    for (let i = 0; i < 4; i++) ints[i] = i + 1;
    t.equal(lib.sum(memory, 4), 10);
    t.equal(lib.sum(ints, 4), 10);
    t.equal(ints[3], 4);
    lib.fill(memory, 0xff, 8);
    t.equal(ints[0], -1);
    t.equal(ints[2], 3);
    const shared = new Int32Array(new SharedArrayBuffer(8));
    lib.fill(shared, 1, 4);
    t.equal(shared[0], 0x01010101);
  };

  cases["Pointer"] = () => {
    t.equal(new Pointer(16), new Pointer(16));
    t.equal(new Pointer(16) instanceof Pointer, true);
    t.equal(new Pointer().toNumber(), 0);
    t.equal(new Pointer(0x1234).toHexString(), "0x1234");
    t.equal(new Pointer(0x1234).toString(), "<Pointer: 0x1234>");
    t.equal(new Pointer(-1).toDecimalString(), "-1");
    t.equal(new Pointer(-1).toBigInt(), is64 ? 2n ** 64n - 1n : 2n ** 32n - 1n);
    t.equal(new Pointer(20n), new Pointer(20));
    t.equal(new Pointer(16).add(4), new Pointer(20));
    t.equal(new Pointer(16).subtract(4), new Pointer(12));
    t.equal(new Pointer(16).add(-4), new Pointer(12));
    t.equal(lib.echo_pointer(new Pointer(48)), new Pointer(48));
    if (is64) t.equal(new Pointer(2n ** 63n).toBigInt(), 2n ** 63n);
    t.throws(() => new Pointer("16"), TypeError);
    t.throws(() => new Pointer(NaN), RangeError);
    t.throws(() => Pointer(16), TypeError);
    t.throws(() => new Pointer(16).add("4"), TypeError);
    t.throws(() => Pointer.prototype.toNumber.call({}), TypeError);
  };

  cases["alloc and free"] = () => {
    const memory = interop.alloc(4);
    t.equal(new Reference(types.int32, memory).value, 0);
    interop.free(memory);
    interop.free(memory);
    interop.free(new Pointer());
    t.throws(() => interop.free(memory.add(1)), TypeError, /owns/);
    t.throws(() => interop.free({}), TypeError);
    t.throws(() => interop.alloc(-1), RangeError);
    t.throws(() => interop.alloc(1.5), RangeError);
    t.throws(() => interop.alloc(2 ** 60), RangeError);
    t.throws(() => interop.alloc("4"), TypeError);
    t.equal(interop.alloc(0) === interop.alloc(0), false);
  };

  cases["memory outlives the pointer that allocated it while something points into it"] = () => {
    const inside = (() => {
      const memory = interop.alloc(1 << 20);
      new Reference(types.int32, memory.add(1024)).value = 77;
      return memory.add(1024);
    })();
    const buffered = (() => interop.handleof(new Int32Array(1000).fill(5)))();
    const referenced = (() => interop.handleof(new Reference(types.int32, 33)))();
    const viewed = (() => {
      const memory = interop.alloc(1 << 20);
      new Int32Array(1);
      const view = new Reference(types.int32, memory);
      view.value = 11;
      return view;
    })();
    for (let i = 0; i < 5; i++) {
      t.gc();
      interop.alloc(1 << 20);
    }
    t.equal(types.int32(inside), 77);
    t.equal(types.int32(buffered), 5);
    t.equal(types.int32(referenced), 33);
    t.equal(viewed.value, 11);
  };

  cases["Reference"] = () => {
    const untyped = new Reference(5);
    t.equal(untyped.value, 5);
    t.equal(untyped[0], 5);
    untyped.value = "text";
    t.equal(untyped.value, "text");
    t.throws(() => untyped[1], RangeError);
    t.throws(() => {
      untyped[1] = 5;
    }, RangeError);
    t.equal(new Reference().value, undefined);
    const typed = new Reference(types.uint8, 300);
    t.equal(typed.value, 255);
    typed[0] = 7;
    t.equal(typed.value, 7);
    t.throws(() => typed[1], RangeError);
    t.throws(() => {
      typed.value = "text";
    }, TypeError, /^Reference: expected a number/);
    t.equal(typed.value, 7);
    t.equal(new Reference(types.double, undefined).value, 0);
    t.throws(() => new Reference(types.void, 1), TypeError);
    t.throws(() => new Reference(null, 1), TypeError);
    t.throws(() => new Reference({}, 1), TypeError);
    t.throws(() => new Reference(types.int32, {}), TypeError);
    t.throws(() => Reference(5), TypeError);
    t.throws(() => new Reference(types.int32, new Pointer()).value, TypeError, /null/);
    t.equal(/^<Reference: 0x[0-9a-f]+>$/.test(String(typed)), true);
  };

  cases["types, sizeof and handleof"] = () => {
    const sizes = { bool: 1, int8: 1, uint8: 1, int16: 2, uint16: 2, int32: 4, uint32: 4, int64: 8, uint64: 8, float: 4, double: 8, slong: is64 ? 8 : 4, ulong: is64 ? 8 : 4 };
    for (const [name, size] of Object.entries(sizes)) t.equal(interop.sizeof(types[name]), size);
    t.equal(Object.keys(types).length, 14);
    t.equal(Object.isFrozen(types), true);
    t.equal(typeof types.int32, "function");
    const pointerSize = is64 ? 8 : 4;
    const callback = new FunctionReference(() => {});
    for (const value of [new Pointer(), new Reference(), Reference, FunctionReference, callback, lib.apply]) {
      t.equal(interop.sizeof(value), pointerSize);
    }
    for (const value of [types.void, 5, null, undefined, {}, () => {}]) {
      t.throws(() => interop.sizeof(value), TypeError, /Unknown type/);
    }
    t.equal(interop.handleof(null), null);
    const pointer = new Pointer(64);
    t.equal(interop.handleof(pointer), pointer);
    t.equal(interop.handleof(new Reference(types.int32, pointer)), pointer);
    t.equal(interop.handleof(new Reference(pointer)), pointer);
    t.equal(interop.handleof(lib.adder()), interop.handleof(lib.adder()));
    for (const value of [undefined, 5, {}, () => {}, callback, new Reference(), new Reference(5)]) {
      t.throws(() => interop.handleof(value), TypeError, /Unknown type/);
    }
    t.throws(() => types.int32(new Pointer()), TypeError, /null/);
    t.throws(() => types.int32(5), TypeError);
  };

  const shapes = {
    ints_3: [{ a: -1, b: 2, c: -3 }, { a: 4, b: -5, c: 6 }],
    long_1: [{ a: -5000000000 }, { a: 7 }],
    longs_2: [{ a: 1, b: -5000000000 }, { a: 6000000000, b: 4 }],
    float_1: [{ a: 1.5 }, { a: -2.5 }],
    floats_2: [{ a: 1.5, b: 2.5 }, { a: 3.5, b: 4.5 }],
    float_and_none: [{ a: 1.5 }, { a: -2.5 }],
    float_and_empty: [{ a: 1.5 }, { a: -2.5 }],
    floats_3: [{ a: 1.5, b: 2.5, c: 3.5 }, { a: 4.5, b: 5.5, c: 6.5 }],
    floats_4: [{ v: [1, 2, 3, 4] }, { v: [5, 6, 7, 8] }],
    floats_5: [{ v: [1, 2, 3, 4, 5] }, { v: [6, 7, 8, 9, 10] }],
    double_1: [{ a: 0.1 }, { a: 0.2 }],
    doubles_2: [{ a: 0.1, b: 0.2 }, { a: 0.3, b: 0.4 }],
    doubles_4: [{ v: [0.1, 0.2, 0.3, 0.4] }, { v: [0.5, 0.6, 0.7, 0.8] }],
    nested_floats: [{ from: { a: 1, b: 2 }, to: { a: 3, b: 4 } }, { from: { a: 5, b: 6 }, to: { a: 7, b: 8 } }],
    float_int: [{ a: 1.5, b: 2 }, { a: -3.5, b: -4 }],
    floats_double: [{ a: 1.5, b: 2.5, c: 0.1 }, { a: 3.5, b: 4.5, c: 0.2 }],
    double_long: [{ a: 0.1, b: 5 }, { a: 0.2, b: -6 }],
    long_float: [{ a: 5, b: 1.5 }, { a: -6, b: 2.5 }],
    nested_point: [{ a: { x: 1, y: 0.1 }, b: 2 }, { a: { x: 3, y: 0.2 }, b: 4 }],
    number: [{ i: 77 }, { f: 1.5 }],
    float_union: [{ v: [1.5, 2.5] }, { a: 3.5 }],
    wide_number: [{ i: -5000000000 }, { d: 0.1 }],
    packed_double: [{ tag: 1, value: 0.1 }, { tag: 2, value: 0.2 }],
    packed_ints: [{ a: 1, b: 4000000000, c: 0.5 }, { a: 2, b: 3, c: 1.5 }],
    flags: [{ a: 5, b: -16, c: 1000000, d: true, e: 1000000000000 }, { a: 2, b: 15, c: 7, d: false, e: 9 }],
    variant: [{ kind: 1, i: 5 }, { kind: 2, d: 0.1 }],
    pointers: [{ name: new Pointer(16), data: null }, { name: null, data: new Pointer(32) }],
    point: [{ x: -1, y: 0.1 }, { x: 2, y: 0.2 }],
  };
  for (const size of [1, 2, 3, 4, 5, 7, 8, 9, 12, 15, 16, 17, 40]) {
    const bytes = (start) => ({ v: Array.from({ length: size }, (_, i) => start + i) });
    shapes["bytes_" + size] = [bytes(1), bytes(101)];
  }

  // Every field `expected` has.
  const checkFields = (actual, expected) => {
    for (const [key, value] of Object.entries(expected)) {
      if (value !== null && typeof value === "object" && !(value instanceof Pointer)) checkFields(actual[key], value);
      else if (actual[key] instanceof Reference) t.equal(interop.handleof(actual[key]), value);
      else t.equal(actual[key], value);
    }
  };
  const checkSeen = (seen, a, b, c) => {
    t.equal(seen.a, a);
    t.equal(seen.b, b);
    t.equal(seen.c, c);
  };

  for (const [name, [first, second]] of Object.entries(shapes)) {
    cases["by value: " + name] = () => {
      const Struct = lib[name];
      const seen = new lib.sentinels();
      t.equal(interop.sizeof(Struct), lib["SIZE_" + name]);
      const pick = lib["pick_" + name];
      checkFields(pick(-1, first, 2.5, second, 3, 0, seen), first);
      checkSeen(seen, -1, 2.5, 3);
      checkFields(pick(4, new Struct(first), 5.5, new Struct(second), -6, 1, seen), second);
      checkSeen(seen, 4, 5.5, -6);
      const late = (which) => lib["late_" + name](1, 2, 3, 4, 5, 1, 2, 3, 4, 5, 6, first, second, first, 7, 0.5, 8, which, seen);
      checkFields(late(0), first);
      checkFields(late(1), second);
      checkFields(late(2), first);
      checkSeen(seen, 7, 21.5, 23);
      let received;
      const result = lib["call_" + name]((a, left, b, right, c) => {
        received = [a, left, b, right, c];
        return right;
      }, first, second);
      checkFields(result, second);
      t.equal(received[0], -1);
      t.equal(received[2], 2.5);
      t.equal(received[4], 2 ** 40);
      checkFields(received[1], first);
      checkFields(received[3], second);
      t.equal(received[1] instanceof Struct, true);
      checkFields(lib["call_" + name](() => first, first, second), first);
    };
  }

  cases["a struct's constructor"] = () => {
    const { point } = lib;
    t.equal(lib.point, point);
    t.equal(point.name, "point");
    t.equal("point" in lib, true);
    const zero = new point();
    t.equal(zero instanceof point, true);
    t.equal(zero.constructor, point);
    t.equal(zero.x, 0);
    t.equal(zero.y, 0);
    const p = new point({ x: 1, y: 2.5 });
    t.equal(JSON.stringify(p), '{"x":1,"y":2.5}');
    t.equal(Object.keys(p).join(), "x,y");
    t.equal(JSON.stringify(Object.assign({}, p)), '{"x":1,"y":2.5}');
    t.equal(Object.keys(new lib.person()).join(), "name,age,next,combine,scores,weights,places");
    t.equal(new point({ y: 3 }).x, 0);
    t.equal(new point({ y: 3 }).y, 3);
    t.equal(new point(null).x, 0);
    const copy = new point(p);
    copy.x = 9;
    t.equal(p.x, 1);
    t.equal(Reflect.deleteProperty(p, "x"), false);
    t.equal(p.x, 1);
    const prototype = point.prototype;
    t.throws(() => {
      point.prototype = {};
    }, TypeError);
    t.equal(point.prototype, prototype);
    p.extra = "kept";
    t.equal(p.extra, "kept");
    class Derived extends point {
      get sum() {
        return this.x + this.y;
      }
    }
    t.equal(new Derived({ x: 1, y: 2 }).sum, 3);
    t.equal(lib.point_y(new Derived({ x: 1, y: 2 })), 2);
    t.throws(() => new (Object.getPrototypeOf(point.prototype).constructor)(), TypeError);
    t.throws(() => new types.int32.constructor(), TypeError);
    for (const value of [5, "text", [1, 2], () => {}, new Int32Array(4), new Reference(5), true]) {
      t.throws(() => new point(value), TypeError, /^point: expected a struct or an object with its fields/);
    }
    t.throws(() => new point(new lib.longs_2()), TypeError, /^point: expected a point, got a longs_2/);
    t.throws(() => new point({ x: "1" }), TypeError, /^point: x: expected a number, got a string/);
    t.throws(() => {
      p.x = "1";
    }, TypeError, /^point\.x: expected a number, got a string/);
    t.equal(p.x, 1);
    const error = new Error("getter");
    t.throws(() => new point({ get x() { throw error; } }), Error, /getter/);
    const sevens = new Proxy({ x: 1 }, { get: () => 7 });
    t.equal(new point(sevens).x, 7);
    t.equal(point.equals(sevens, { x: 7, y: 7 }), true);
    t.equal(lib.point_y(sevens), 7);
    t.equal(new point(new Proxy(p, {})).x, 1);
  };

  cases["a struct is a view of memory"] = () => {
    const { point } = lib;
    const memory = interop.alloc(interop.sizeof(point) * 2);
    const view = point(memory);
    t.equal(interop.handleof(view), memory);
    view.x = 5;
    t.equal(types.int32(memory), 5);
    t.equal(point(memory).x, 5);
    const copied = new point(memory);
    t.equal(copied.x, 5);
    view.x = 6;
    t.equal(copied.x, 5);
    const second = point(memory.add(interop.sizeof(point)));
    second.x = 7;
    t.equal(new Reference(point, memory)[1].x, 7);
    const buffer = new ArrayBuffer(interop.sizeof(point));
    point(buffer).x = 8;
    t.equal(new Int32Array(buffer)[0], 8);
    t.throws(() => point(new ArrayBuffer(4)), RangeError, /4 bytes/);
    t.throws(() => point(new Pointer()), TypeError, /null/);
    t.throws(() => new point(new Pointer()), TypeError, /null/);
    t.throws(() => point({ x: 1 }), TypeError, /'new'/);
    t.throws(() => point(), TypeError);
    const inside = (() => {
      const owner = new lib.nested_point({ a: { x: 3, y: 4 } });
      return [owner.a, interop.handleof(owner), point(interop.alloc(1 << 20))];
    })();
    for (let i = 0; i < 5; i++) {
      t.gc();
      interop.alloc(1 << 20);
    }
    t.equal(inside[0].x, 3);
    t.equal(types.int32(inside[1]), 3);
    inside[2].x = 4;
    t.equal(inside[2].x, 4);
  };

  cases["equals"] = () => {
    const { point, nested_point, number, flags } = lib;
    t.equal(point.equals(new point({ x: 1, y: 2 }), new point({ x: 1, y: 2 })), true);
    t.equal(point.equals(new point({ x: 1, y: 2 }), { x: 1, y: 2 }), true);
    t.equal(point.equals({ x: 1 }, { x: 1, y: 2 }), false);
    t.equal(point.equals(new point(), new lib.longs_2()), false);
    t.equal(point.equals(null, new point()), false);
    t.equal(point.equals(), false);
    t.equal(nested_point.equals({ a: { x: 1 }, b: 2 }, { a: { x: 1 }, b: 2 }), true);
    t.equal(nested_point.equals({ a: { x: 1 }, b: 2 }, { a: { x: 3 }, b: 2 }), false);
    t.equal(number.equals({ i: 0x3fc00000 }, { f: 1.5 }), true);
    t.equal(flags.equals({ a: 1, e: 5 }, { a: 1, e: 5 }), true);
    t.equal(flags.equals({ a: 1, e: 5 }, { a: 1, e: 6 }), false);
    // Whatever is between the fields does not count.
    const dirty = interop.alloc(interop.sizeof(point));
    lib.fill(dirty, 0xff, interop.sizeof(point));
    Object.assign(point(dirty), { x: 1, y: 2 });
    t.equal(point.equals(point(dirty), { x: 1, y: 2 }), true);
    const { point_union } = lib;
    const dirtyUnion = interop.alloc(interop.sizeof(point_union));
    lib.fill(dirtyUnion, 0xff, interop.sizeof(point_union));
    Object.assign(point_union(dirtyUnion).p, { x: 1, y: 2 });
    t.equal(point_union.equals(point_union(dirtyUnion), { p: { x: 1, y: 2 } }), true);
    t.equal(point_union.equals(point_union(dirtyUnion), { p: { x: 1, y: 3 } }), false);
    t.equal(point_union.equals(point_union(dirtyUnion), { p: { x: 2, y: 2 } }), false);
  };

  cases["nested structs and arrays"] = () => {
    const n = new lib.nested_point({ a: { x: 1, y: 2 }, b: 3 });
    t.equal(n.a, n.a);
    n.a.x = 5;
    t.equal(n.a.x, 5);
    const { a } = n;
    n.a = { x: 6 };
    t.equal(a.x, 6);
    t.equal(a.y, 0);
    n.a = new lib.point({ x: 7, y: 8 });
    t.equal(a.y, 8);
    n.a = { ...n.a, x: 9 };
    t.equal(n.a.x, 9);
    t.equal(n.a.y, 8);
    for (const value of [5, [1, 2], new lib.longs_2(), new Pointer(16), new ArrayBuffer(16)]) {
      t.throws(() => {
        n.a = value;
      }, TypeError, /^nested_point\.a: /);
    }
    t.throws(() => {
      n.a = { x: 1, y: "2" };
    }, TypeError, /^nested_point\.a: y: /);
    t.equal(n.a.x, 9);
    n.a = null;
    t.equal(n.a.x, 0);
    Array.prototype[0] = { x: 99 };
    try {
      t.equal(new lib.nested_point().a.x, 0);
    } finally {
      delete Array.prototype[0];
    }

    const p = new lib.person({ weights: [1, 2, 3], places: [{ x: 1 }, { x: 2 }] });
    t.equal(p.weights, p.weights);
    t.equal(p.weights[2], 3);
    p.weights[2] = 4;
    t.equal(p.weights[2], 4);
    p.weights = [5];
    t.equal(p.weights[0], 5);
    t.equal(p.weights[2], 0);
    p.weights = new Float64Array([1.5, 2.5]);
    t.equal(p.weights[1], 2.5);
    p.weights = new Int8Array([1, -2, 3]);
    t.equal(p.weights[1], -2);
    p.places = [p.places[1], p.places[0]];
    t.equal(p.places[0].x, 2);
    t.equal(p.places[1].x, 1);
    p.places[1].x = 3;
    t.equal(new lib.person({ ...p }).places[1].x, 3);
    t.throws(() => {
      p.weights = [1, 2, 3, 4];
    }, RangeError, /4 values.*3/);
    t.throws(() => {
      p.weights = 5;
    }, TypeError, /expected an array/);
    t.throws(() => {
      p.weights = p.places;
    }, TypeError, /Reference to something else/);
    const deep = (() => new lib.person({ places: [{ x: 1 }, { x: 77 }] }).places[1])();
    t.gc();
    t.equal(deep.x, 77);
  };

  cases["unions and bitfields"] = () => {
    const n = new lib.number({ f: 1.5 });
    t.equal(n.i, 0x3fc00000);
    n.i = 0x40000000;
    t.equal(n.f, 2);
    const v = new lib.variant({ kind: 2, d: 0.5 });
    t.equal(v.d, 0.5);
    v.i = 5;
    t.equal(v.i, 5);
    t.equal(Object.keys(v).join(), "kind,i,d");
    const f = new lib.flags({ a: 7, b: -1, c: 5, d: true, e: 2 ** 39 });
    f.c = 2 ** 30;
    t.equal([f.a, f.b, f.c, f.d, f.e].join(), "7,-1,1048575,true,549755813888");
    f.a = 100;
    f.b = -100;
    f.d = 0;
    f.e = -1;
    t.equal([f.a, f.b, f.c, f.d, f.e].join(), "7,-16,1048575,false,0");
    f.b = 100;
    t.equal(f.b, 15);
    t.equal(f.a, 7);
  };

  cases["pointers to structs"] = () => {
    const { point } = lib;
    const origin = lib.origin();
    t.equal(origin instanceof Reference, true);
    t.equal(origin.value instanceof point, true);
    t.equal(origin.value.x, 3);
    t.equal(lib.point_y(origin), 4.5);
    t.equal(lib.point_y(interop.handleof(origin)), 4.5);
    t.equal(lib.point_y({ y: 2.5 }), 2.5);
    const p = new point({ x: 1, y: 2 });
    lib.move_point(p, 5);
    t.equal(p.x, 6);
    lib.move_point(new Proxy(p, {}), 1);
    t.equal(p.x, 7);
    const reference = new Reference(p);
    lib.move_point(reference, 1);
    t.equal(p.x, 8);
    t.equal(reference.value, p);
    t.equal(interop.handleof(reference), interop.handleof(p));
    const out = new Reference();
    lib.get_point(out);
    t.equal(out.value.x, 8);
    t.equal(out.value.y, 9.5);
    const typed = new Reference(point, { x: 1 });
    lib.get_point(typed);
    t.equal(typed.value.y, 9.5);
    typed.value = { x: 2 };
    t.equal(typed.value.y, 0);
    const several = new Reference(point, interop.alloc(3 * interop.sizeof(point)));
    several[0] = { x: 1, y: 2 };
    several[1] = new point({ x: 3, y: 4 });
    several[2] = several[1];
    t.equal(lib.sum_points(several, 3), 17);
    t.equal(lib.sum_points(lib.corners, 2), 10);
    t.throws(() => lib.point_y(new lib.longs_2()), TypeError, /^point_y: argument 1: a pointer to longs_2 where one to point/);
    t.throws(() => lib.point_y(new Reference(new lib.longs_2())), TypeError, /longs_2/);
    t.throws(() => lib.sum(p, 1), TypeError, /handleof/);
    t.throws(() => lib.point_y(5), TypeError, /expected a struct, a Pointer or a Reference, got a number/);
    t.throws(() => lib.point_y({ y: "1" }), TypeError, /^point_y: argument 1: y: expected a number/);
    t.equal(lib.echo_pointer(p), interop.handleof(p));
    t.equal(lib.point_y(interop.handleof(new lib.double_long({ b: 0 }))), 0);
    t.equal(interop.sizeof(p), interop.sizeof(point));
    t.equal(lib.read_over_aligned({ a: 5 }), 5);
    t.equal(lib.read_over_aligned(new lib.over_aligned({ a: 6 })), 6);
    t.equal(lib.read_over_aligned(new Reference(lib.over_aligned, { a: 7 })), 7);
  };

  cases["pointers in structs"] = () => {
    const { person } = lib;
    const p = new person({ name: "Zoë", age: 5 });
    t.gc();
    t.equal(lib.name_length(p), 4);
    t.equal(interop.stringFromCString(p.name), "Zoë");
    p.name = "a longer name";
    t.gc();
    t.equal(lib.name_length(p), 13);
    t.equal(lib.name_length({ name: "literal" }), 7);
    t.equal(p.next, null);
    p.next = { age: 6, next: { age: 7, name: "inner" } };
    t.gc();
    t.equal(lib.total_age(p), 18);
    t.equal(interop.stringFromCString(p.next.value.next.value.name), "inner");
    p.next.value.age = 16;
    t.equal(lib.total_age(p), 28);
    p.next = new person({ age: 1 });
    t.equal(lib.total_age(p), 6);
    p.next = p;
    t.equal(p.next.value.age, 5);
    p.next = null;
    t.equal(lib.total_age({ age: 1, next: { age: 2, next: { age: 3 } } }), 6);
    p.scores = new Int32Array([4, 5]);
    t.gc();
    t.equal(p.scores[1], 5);
    p.scores = new Reference(types.int32, 9);
    t.gc();
    t.equal(p.scores.value, 9);
    const combine = new FunctionReference((a, b) => a * b);
    p.combine = combine;
    t.equal(p.combine, combine);
    t.equal(lib.combined(p, 3, 4), 12);
    p.combine = lib.adder();
    t.equal(p.combine(3, 4), 7);
    t.equal(lib.combined(p, 3, 4), 7);
    t.equal(lib.combined({ combine: (a, b) => a - b }, 5, 3), 2);
    t.throws(() => {
      p.combine = () => 1;
    }, TypeError, /^person\.combine: .*FunctionReference/);
    t.throws(() => {
      p.next = "text";
    }, TypeError, /^person\.next: /);
    t.throws(() => {
      p.next = new lib.point();
    }, TypeError, /^person\.next: a pointer to point/);
  };

  cases["what a struct points at lives as long as its copies"] = () => {
    const { person } = lib;
    const churn = () => {
      for (let i = 0; i < 3; i++) {
        t.gc();
        for (let j = 0; j < 50; j++) new person({ name: "x".repeat(20 + j), next: { name: "y".repeat(20 + j) } });
      }
    };
    const make = () => new person({ name: "a name to keep", next: { name: "another one" }, scores: new Int32Array(1000).fill(3) });
    const copy = (() => new person(make()))();
    const list = new Reference(person, interop.alloc(2 * interop.sizeof(person)));
    (() => {
      list[1] = make();
      list[0] = list[1];
      list[1] = null;
    })();
    const holder = (() => new Reference(person, make()))();
    const untyped = (() => {
      const reference = new Reference(make());
      const p = new person({ next: reference });
      reference.value = make();
      return p;
    })();
    const name = (() => make().name)();
    const next = (() => make().next)();
    const handle = (() => interop.handleof(make()))();
    churn();
    const fromPointer = (() => new person(interop.handleof(make())))();
    churn();
    for (const p of [copy, list[0], holder.value, untyped.next.value, person(handle), fromPointer]) {
      t.equal(interop.stringFromCString(p.name), "a name to keep");
      t.equal(interop.stringFromCString(p.next.value.name), "another one");
      t.equal(p.scores[999], 3);
    }
    t.equal(interop.stringFromCString(name), "a name to keep");
    t.equal(interop.stringFromCString(next.value.name), "another one");
    const proxied = (() => person(new Reference(new Proxy(make(), {}))).name)();
    churn();
    t.equal(interop.stringFromCString(proxied), "a name to keep");
  };

  cases["a function lives as long as what a struct gave for its code"] = () => {
    const make = () => {
      const f = new FunctionReference((a, b) => a * 10 + b);
      t.equal(lib.apply(f, 1, 2), 12);
      return f;
    };
    const data = (() => new lib.pointers({ data: make() }).data)();
    const handle = (() => new lib.pointers({ data: interop.handleof(make()) }).data)();
    const combine = (() => new lib.person({ combine: interop.handleof(make()) }).combine)();
    const makeAnotherType = () => new lib.int_functions({ f: [interop.handleof(make())] }).f[0];
    const asAnotherType = (() => makeAnotherType())();
    let functions = (() => [makeAnotherType(), makeAnotherType(), makeAnotherType()])();
    // The Pointers they were made from keep the callbacks as well.
    for (let i = 0; i < 3; i++) t.gc();
    const stored = (() => new lib.person({ combine: functions[0] }))();
    const storedData = (() => new lib.pointers({ data: functions[1] }).data)();
    const storedHandle = (() => interop.handleof(functions[2]))();
    functions = null;
    for (let i = 0; i < 3; i++) t.gc();
    t.equal(lib.apply(data, 1, 2), 12);
    t.equal(lib.apply(handle, 1, 2), 12);
    t.equal(lib.apply(combine, 1, 2), 12);
    t.equal(lib.apply(interop.handleof(asAnotherType), 1, 2), 12);
    t.equal(lib.combined(stored, 1, 2), 12);
    t.equal(lib.apply(storedData, 1, 2), 12);
    t.equal(lib.apply(storedHandle, 1, 2), 12);
    const f = make();
    t.equal(new lib.person({ combine: interop.handleof(f) }).combine, f);
  };

  cases["structs from functions and variables"] = () => {
    const made = lib.make_person("Ada", 36);
    t.equal(made instanceof lib.person, true);
    t.equal(interop.stringFromCString(made.name), "Ada");
    t.equal(made.age, 36);
    t.equal(made.weights[1], 0.5);
    t.equal(made.places[1].x, 7);
    t.equal(lib.find_person(-1), null);
    t.equal(lib.find_person(9).value.age, 9);
    t.equal(lib.home.y, 2);
    lib.home.x = 5;
    t.equal(lib.home.x, 5);
    t.equal(interop.handleof(lib.home), interop.handleof(lib.home));
    t.equal(lib.corners[1].y, 4);
    const nobody = lib.nobody;
    nobody.name = "somebody";
    t.gc();
    t.equal(interop.stringFromCString(lib.nobody.name), "somebody");
    const churn = () => {
      for (let i = 0; i < 3; i++) {
        t.gc();
        for (let j = 0; j < 50; j++) new lib.person({ name: "x".repeat(300 + j) });
      }
    };
    (() => {
      lib.nobody.name = "n".repeat(300);
      lib.nobody.next = { name: "m".repeat(300) };
    })();
    churn();
    t.equal(interop.stringFromCString(lib.nobody.name), "n".repeat(300));
    t.equal(interop.stringFromCString(lib.nobody.next.value.name), "m".repeat(300));
    lib.nobody.name = null;
    lib.nobody.next = null;
  };

  cases["structs a function gives to native code"] = () => {
    t.equal(lib.returned_name_length((age) => ({ name: "n".repeat(300), age })), 300);
    t.equal(lib.returned_name_length(() => {
      const p = new lib.person({ name: "gone after the call" });
      return p;
    }), 19);
    const churn = () => {
      t.gc();
      for (let i = 0; i < 100; i++) new lib.person({ name: "x".repeat(40), next: { name: "y".repeat(40) } });
    };
    const value = () => ({ name: "n".repeat(40), next: { name: "m".repeat(40) } });
    t.equal(lib.later_name_length(value, churn), 80);
    t.equal(lib.later_name_length(() => new lib.person(value()), churn), 80);
    t.equal(lib.returned_point_x(() => ({ x: 5 })), 5);
    t.equal(lib.returned_point_x(() => new lib.point({ x: 6 })), 6);
    t.throws(() => lib.returned_name_length(() => new lib.point()), TypeError, /expected a person, got a point/);
    let kept;
    lib.call_point((a, p) => {
      kept = p;
      return p;
    }, { x: 1, y: 2 }, {});
    t.gc();
    t.equal(kept.y, 2);
  };

  cases["what a struct points at when JS changes it during a call"] = () => {
    const churn = () => {
      for (let i = 0; i < 3; i++) {
        t.gc();
        for (let j = 0; j < 50; j++) new lib.person({ name: "x".repeat(300 + j) });
      }
    };
    const p = (() => new lib.pointers({ name: "n".repeat(300) }))();
    let name;
    lib.call_pointers((a, value) => {
      p.name = null;
      churn();
      name = interop.stringFromCString(value.name);
    }, p, {});
    t.equal(name, "n".repeat(300));
    const buffer = new ArrayBuffer(4096);
    new Uint8Array(buffer).fill(97, 0, 300);
    const literal = {
      name: buffer,
      get age() {
        buffer.transfer(1 << 20);
        churn();
        return 1;
      },
    };
    t.equal(lib.name_length(literal), 300);
    const bytes = new Uint8Array(4096).fill(97, 0, 200);
    let last;
    lib.call_pointers((a, value) => {
      last = new Reference(types.uint8, value.data)[199];
    }, { data: new Reference(bytes) }, {
      get name() {
        bytes.buffer.transfer(1 << 20);
        churn();
      },
    });
    t.equal(last, 97);
  };

  cases["a struct a function returns fills no more than its size"] = () => {
    t.equal(lib.overrun_bytes_3(() => ({ v: [1, 2, 3] })), 0);
    t.equal(lib.overrun_packed_3(() => ({ a: 1, b: 2 })), 0);
  };

  cases["a getter that uses the memory being filled"] = () => {
    let seen;
    const r = new Reference({
      get x() {
        seen = r.value;
        return "not a number";
      },
    });
    t.throws(() => lib.move_point(r, 1), TypeError, /x: expected a number/);
    t.equal(seen, r.value);
    const typed = new Reference({
      get x() {
        if (depth++ === 0) lib.move_point(typed, 5);
        return 1;
      },
    });
    let depth = 0;
    lib.move_point(typed, 1);
    t.equal(typed.value.x, 7);
  };

  cases["memory of a buffer that JS transfers"] = () => {
    const { point } = lib;
    const buffer = new ArrayBuffer(4096);
    const view = point(buffer);
    const inside = point(new Uint8Array(buffer, 8));
    const handle = interop.handleof(new Uint8Array(buffer, 16));
    const p = new lib.person({ scores: buffer });
    view.x = 1;
    const moved = buffer.transfer(1 << 20);
    t.gc();
    view.x = 2;
    inside.x = 3;
    new Reference(types.int32, handle).value = 4;
    t.gc();
    t.equal(view.x, 2);
    t.equal(inside.x, 3);
    t.equal(types.int32(handle), 4);
    t.equal(p.scores[0], 2);
    t.equal(new Int32Array(moved)[0], 1);
    const nested = lib.nested_point(new ArrayBuffer(4096));
    const other = new ArrayBuffer(4096);
    const target = lib.nested_point(other);
    target.a = { get x() { other.transfer(1 << 20); return 6; } };
    t.equal(target.a.x, 6);
    t.equal(nested.a.x, 0);
    const resizable = new ArrayBuffer(64, { maxByteLength: 128 });
    for (const use of [() => point(resizable), () => interop.handleof(resizable), () => (p.scores = resizable), () => lib.sum(resizable, 4), () => lib.sum(new Int32Array(resizable), 4), () => lib.name_length({ name: resizable })]) {
      t.throws(use, TypeError, /resizable/);
    }
    t.equal(lib.sum(resizable.slice(), 4), 0);
  };

  cases["a pointer that native code replaces"] = () => {
    const owned = interop.alloc(16);
    const p = new lib.pointers({ data: owned });
    lib.advance_data(p, 4);
    t.equal(p.data, owned.add(4));
    t.throws(() => interop.free(p.data), TypeError, /owns/);
    lib.replace_data(p);
    interop.free(p.data);
    p.data = null;
    const inside = (() => {
      const q = new lib.pointers({ data: interop.alloc(1 << 20) });
      lib.advance_data(q, 1024);
      return q.data;
    })();
    for (let i = 0; i < 5; i++) {
      t.gc();
      interop.alloc(1 << 20);
    }
    const value = new Reference(types.int32, inside);
    value.value = 5;
    t.equal(value.value, 5);
  };

  cases["arrays of a struct"] = () => {
    const a = new lib.arrays({ two: [1, 2], four: [3, 4, 5, 6] });
    t.throws(() => {
      a.four = a.two;
    }, RangeError, /4 values.*2/);
    t.throws(() => {
      a.two = a.four;
    }, RangeError, /2 values.*4/);
    a.four = new lib.arrays({ four: [7, 8, 9, 10] }).four;
    t.equal(a.four[3], 10);
    t.equal(a.two[1], 2);
    t.throws(() => {
      a.two[2] = 5;
    }, RangeError, /2 values.*index 2/);
    t.throws(() => a.two[2], RangeError, /2 values.*index 2/);
    t.throws(() => lib.primes[5], RangeError, /5 values/);
    t.equal(a.four[0], 7);
    t.equal(new Reference(types.int32, interop.handleof(a.two))[2], 7);
    const twice = new FunctionReference((value) => value * 2);
    const ints = new lib.int_functions({ f: [twice] });
    const doubles = new lib.double_functions();
    t.throws(() => {
      doubles.f = ints.f;
    }, TypeError, /Reference to something else/);
    const more = new lib.int_functions();
    more.f = ints.f;
    t.equal(more.f[0], twice);
  };

  cases["structs from another thread"] = async () => {
    let resolve;
    const called = new Promise((r) => (resolve = r));
    const visit = new FunctionReference((value, bytes) => resolve([value, bytes]));
    lib.visit_on_thread(visit, { x: 4, y: 0.25 }, shapes.bytes_40[0]);
    const [value, bytes] = await called;
    t.equal(value.x, 4);
    t.equal(value.y, 0.25);
    checkFields(bytes, shapes.bytes_40[0]);
    t.equal(typeof visit, "function");
  };

  cases["structs that can't be passed by value"] = () => {
    for (const [name, pattern] of [["take_counted", /flexible array/], ["take_over_aligned", /alignment/], ["take_no_bytes", /empty/], ["take_padded", /padded/]]) {
      t.equal(lib[name], undefined);
      t.throws(() => t.resolve(name), Error, pattern);
    }
    const { counted } = lib;
    const memory = interop.alloc(16);
    const value = counted(memory);
    value.count = 2;
    t.equal(value.values, memory.add(4));
    const values = new Reference(types.int32, value.values);
    values[0] = 5;
    values[1] = 6;
    t.equal(lib.sum_counted(value), 11);
    t.throws(() => {
      value.values = [1];
    }, TypeError, /without a length/);
  };

  cases["constants"] = () => {
    t.equal(lib.CALLS_VERSION, "1.2.3");
    t.equal(lib.CALLS_FLAG, 128);
    t.equal(lib.GREEN, 5);
    t.equal(lib.color.RED, 0);
    t.equal(lib.color[5], "GREEN");
    t.equal(lib.color[6], "LAST");
    t.equal(Object.isFrozen(lib.color), true);
    t.equal(lib.color, lib.color);
  };

  cases["variables are read every time"] = () => {
    const before = lib.counter;
    t.equal(lib.bump_counter(), before + 1);
    t.equal(lib.counter, before + 1);
    t.equal(lib.primes[4], 11);
    t.equal(lib.grid[1][2], 6);
    t.equal(interop.stringFromCString(lib.label), "first");
    t.equal(lib.current_operation(2, 3), 5);
  };

  cases["what a library does not have"] = () => {
    t.equal(lib.nothing, undefined);
    for (const name of ["missing_function", "missing_variable"]) {
      t.equal(lib[name], undefined);
      t.equal(name in lib, false);
      t.throws(() => t.resolve(name), Error, /is not exported by libcalls\.so/);
    }
  };

  cases["function pointers"] = () => {
    const add = lib.adder();
    t.equal(add(2, 3), 5);
    t.equal(lib.adder(), add);
    t.equal(lib.apply(add, 4, 5), 9);
    t.equal(lib.apply(interop.handleof(add), 4, 5), 9);
    t.equal(lib.apply((a, b) => a * b, 4, 5), 20);
    t.equal(lib.apply_twice((a, b) => a + b, (a, b) => a * b, 4), 10);
    const reference = new FunctionReference((a, b) => a - b);
    t.equal(reference(5, 3), 2);
    t.equal(lib.apply(reference, 5, 3), 2);
    const code = interop.handleof(reference);
    t.equal(code instanceof Pointer, true);
    t.equal(lib.apply(code, 5, 3), 2);
    t.equal(lib.echo_pointer(reference), code);
    const visit = new FunctionReference((f) => f.value(2.25) * 100);
    t.equal(lib.visit_int_function(visit), 400);
    t.equal(lib.visit_double_function(visit), 450);
    // C removes a listener by comparing it.
    t.equal(lib.are_same_function(reference, reference), true);
    t.equal(lib.are_same_function(reference, code), true);
    t.throws(() => new FunctionReference({}), TypeError);
    t.throws(() => FunctionReference(() => {}), TypeError);
    const f = () => {};
    t.equal(new FunctionReference(f), f);
    t.equal(new FunctionReference(f), new FunctionReference(f));
  };

  cases["what native code passes to a function and gets from it"] = () => {
    const seen = [];
    lib.each(new Int32Array([3, 1, 2]), 3, (value, context) => seen.push(value, context), new Pointer(32));
    t.equal(seen.length, 6);
    t.equal(seen[4], 2);
    t.equal(seen[5], new Pointer(32));
    t.equal(lib.call_int8((v) => v - 256, 200), -56);
    t.equal(lib.call_float((v) => v / 2, 3), 1.5);
    t.equal(lib.call_bool((v) => !v, true), false);
    t.equal(lib.call_int64((v) => -v, 2n ** 60n), -(2n ** 60n));
    t.equal(lib.returned_length((i) => "x".repeat(i), 300), 300);
    t.equal(lib.returned_length(() => null, 1), 0);
    const churn = () => {
      for (let i = 0; i < 3; i++) {
        t.gc();
        for (let j = 0; j < 50; j++) lib.returned_length(() => "y".repeat(j), 0);
      }
    };
    const name = (i) => "x".repeat(i * 300);
    t.equal(lib.first_returned_length(name, name, churn), 300);
    let nested = 0;
    const nesting = (i) => {
      if (i === 2 && nested === 0) {
        nested = 1;
        nested = lib.first_returned_length(nesting, nesting, churn);
      }
      return "x".repeat(i * 300);
    };
    t.equal(lib.first_returned_length(nesting, nesting, churn), 300);
    t.equal(nested, 300);
    t.equal(lib.apply(() => {}, 1, 1), 0);
  };

  cases["what a function throws comes out of the call"] = () => {
    const error = new Error("from JS");
    let calls = 0;
    let caught;
    try {
      lib.each(new Int32Array(3), 3, () => {
        calls++;
        throw error;
      }, null);
    } catch (e) {
      caught = e;
    }
    t.equal(caught, error);
    t.equal(calls, 1);
    t.throws(() => lib.apply(() => "text", 1, 2), TypeError, /expected a number, got a string/);
    t.throws(() => lib.each(new Int32Array(1), 1, () => {
      throw undefined;
    }, null), undefined);
    t.equal(lib.apply((a, b) => {
      try {
        return lib.apply(() => {
          throw error;
        }, 0, 0);
      } catch (e) {
        return e === error ? a + b : -1;
      }
    }, 1, 2), 3);
  };

  cases["a listener kept with a FunctionReference"] = () => {
    const events = [];
    const listener = new FunctionReference((event, name) => events.push(event + interop.stringFromCString(name)));
    lib.set_listener(listener);
    t.gc();
    lib.fire(1);
    lib.fire(2);
    t.equal(events.join(), "1event,2event");
    lib.set_listener(null);
    lib.fire(3);
    t.equal(events.length, 2);
  };

  cases["a late call to a function that is gone is dropped"] = () => {
    let calls = 0;
    lib.set_listener(() => calls++);
    lib.fire(1);
    t.equal(calls, 0);
    lib.set_listener(null);
  };

  cases["a call from another thread runs later when it returns nothing"] = async () => {
    const events = [];
    let resolve;
    const called = new Promise((r) => (resolve = r));
    const listener = new FunctionReference((event) => {
      events.push(event);
      resolve();
    });
    lib.set_listener(listener);
    lib.fire_on_thread(9);
    t.equal(events.length, 0);
    await called;
    lib.set_listener(null);
    t.equal(events.join(), "9");
    let calls = 0;
    t.equal(lib.apply_on_thread(() => ++calls, 1, 2), 0);
    t.equal(calls, 0);
    // Still reachable, so not collected while the call was on its way.
    t.equal(typeof listener, "function");
  };

  return cases;
};
