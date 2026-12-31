export interface EncodingBinding {
  encodeInto(source: string, dest: Uint8Array): void;
  encodeIntoResults: Uint32Array;
  encodeUtf8String(str: string): Uint8Array;
  encodeUtf8String(str: string, scratch: Uint8Array): Uint8Array | number;
  decodeUTF8(buffer: ArrayBufferView | ArrayBuffer | SharedArrayBuffer, ignoreBOM?: boolean, hasFatal?: boolean): string;
  toASCII(input: string): string;
  toUnicode(input: string): string;
}
