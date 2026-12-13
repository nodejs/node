export interface YAMLBinding {
  parse(input: string | ArrayBufferView | ArrayBuffer | SharedArrayBuffer, throwIfInvalid: boolean): unknown;
}
