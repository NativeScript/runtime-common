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

  cases["structs behind pointers"] = () => {
    const origin = lib.origin();
    t.equal(origin instanceof Reference, true);
    t.equal(lib.point_y(origin), 4.5);
    t.equal(lib.point_y(interop.handleof(origin)), 4.5);
    t.throws(() => origin.value, TypeError, /struct/);
    for (const name of ["by_value", "point"]) {
      t.equal(lib[name], undefined);
      t.equal(name in lib, false);
      t.throws(() => t.resolve(name), Error, /struct.*not support/);
    }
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
