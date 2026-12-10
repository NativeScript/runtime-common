export type Equals<A, B> =
  (<T>() => T extends A ? 1 : 2) extends <T>() => T extends B ? 1 : 2 ? true : false;

/** Fails to compile unless `T` is `true`. */
export function assert<T extends true>(): void {}

/** Fails to compile unless the argument is assignable to `T`. */
export function accepts<T>(_value: T): void {}
