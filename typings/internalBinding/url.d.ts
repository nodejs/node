import type { urlUpdateActions } from 'internal/url'

export interface URLBinding {
  urlComponents: Int32Array;

  domainToASCII(input: string): string;
  domainToUnicode(input: string): string;
  canParse(input: string): boolean;
  canParse(input: string, base: string): boolean;
  canParseFast(input: string): -1 | 0 | 1;
  canParseFast(input: string, base: string): -1 | 0 | 1;
  format(input: string, fragment?: boolean, unicode?: boolean, search?: boolean, auth?: boolean): string;
  parse(input: string, base?: string, raiseException?: boolean): string | undefined;
  parseFast(input: string): -2 | -1 | 0 | 1;
  parseFast(input: string, base: string): -2 | -1 | 0 | 1;
  takeParsedHref(): string;
  throwInvalidURL(input: string, base?: string): never;
  update(input: string, actionType: typeof urlUpdateActions, value: string): string | false;
  getOrigin(input: string): string;
  pathToFileURL(input: string, isWindows: boolean, hostname?: string): string;
}
