// Stands in for the iOS SDK typings' Foundation module, which the iOS entry
// point names.
declare module "ns:native/ios/Foundation" {
  export class NSData {
    private readonly nsDataBrand: void;
    readonly length: number;
  }
}
