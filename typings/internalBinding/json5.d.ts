export interface JSON5Binding {
  parse(text: string): unknown;
  isIdentifierName(text: string): boolean;
}
