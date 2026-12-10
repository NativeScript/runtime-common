// The fallback declarations the Android typings generator writes into
// android-declarations.d.ts with --ns-native-modules, so its output compiles
// without these typings.
declare module "ns:interop" {
	interface ClassOptions { readonly "ns:interop.ClassOptions"?: never }
	interface NativeOptions { readonly "ns:interop.NativeOptions"?: never }
}
declare module "ns:interop/android" {
	interface JavaArray<T> extends Record<number, T> { length: number; }
}
