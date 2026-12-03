export interface YAMLBinding {
  parse(text: string, throwIfInvalid: boolean): unknown;
}
