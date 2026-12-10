// The iOS runtime's additions to the shared declarations: the `ios` keys of
// the platform options, `ns:interop/ios`, and the members of the shared
// modules only iOS has. Include it in an iOS program with
//
//   /// <reference types="@nativescript/runtime-types/ios" />
//
// `bufferFromData` names Foundation's NSData, so the program also needs the
// iOS SDK typings' `ns:native/ios/Foundation` module.

/// <reference path="../index.d.ts" />
/// <reference path="./ns-interop-ios.d.ts" />
/// <reference path="./ns-native-ios.d.ts" />
/// <reference path="./ns-runtime-ios.d.ts" />
/// <reference path="./ns-worker-threads-ios.d.ts" />
