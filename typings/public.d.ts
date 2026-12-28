/// <reference lib="esnext.disposable" />

declare namespace NodeJS {
  type BufferEncoding = globalThis.BufferEncoding;
  type Require = NodeRequire;
  type TypedArray = Int8Array | Uint8Array | Uint8ClampedArray | Int16Array | Uint16Array |
    Int32Array | Uint32Array | Float32Array | Float64Array | BigInt64Array | BigUint64Array;
  type ArrayBufferView = TypedArray | DataView;

  interface Dict<T> {
    [name: string]: T | undefined;
  }
  type ReadOnlyDict<T> = Readonly<Dict<T>>;

  interface ProcessEnv extends Dict<string> {}

  interface CallSite {
    getThis(): unknown;
    getTypeName(): string | null;
    getFunction(): Function | undefined;
    getFunctionName(): string | null;
    getMethodName(): string | null;
    getFileName(): string | null;
    getLineNumber(): number | null;
    getColumnNumber(): number | null;
    getEnclosingLineNumber(): number | null;
    getEnclosingColumnNumber(): number | null;
    getEvalOrigin(): string | undefined;
    getPosition(): number;
    getPromiseIndex(): number | null;
    getScriptNameOrSourceURL(): string | null;
    getScriptHash(): string;
    isToplevel(): boolean;
    isEval(): boolean;
    isNative(): boolean;
    isConstructor(): boolean;
    isAsync(): boolean;
    isPromiseAll(): boolean;
  }

  interface ProcessVersions {
    readonly node: string;
    readonly v8: string;
    readonly [component: string]: string | undefined;
  }

  // Embedders can narrow inherited properties, such as the optional warning
  // flags, when they augment NodeJS.Process.
  interface ProcessProperties {
    env: ProcessEnv;
    mainModule?: Module;
    noDeprecation?: boolean;
    throwDeprecation?: boolean;
    traceDeprecation?: boolean;
    traceProcessWarnings?: boolean;
    readonly versions: ProcessVersions;
    readonly release: ProcessRelease;
  }
  interface Process extends EventEmitter, ProcessProperties {}
  interface ProcessRelease {
    readonly name: string;
    readonly lts?: string;
    readonly sourceUrl?: string;
    readonly headersUrl?: string;
    readonly libUrl?: string;
  }
  type Architecture = Process['arch'];
  type CpuUsage = ReturnType<Process['cpuUsage']>;
  type MemoryUsage = ReturnType<Process['memoryUsage']>;
  type ResourceUsage = ReturnType<Process['resourceUsage']>;
  type SignalsListener = (signal: Signals) => void;
  type UncaughtExceptionOrigin = 'uncaughtException' | 'unhandledRejection';

  // Inferred require() bindings cannot be used as assertion functions (TS2775).
  // Preserve assertion signatures on explicit imports and annotated bindings.
  interface RequireAssert extends Omit<typeof import('node:assert'), 'ok' | 'strict'> {
    (...args: Parameters<typeof import('node:assert')>): void;
    ok(...args: Parameters<typeof import('node:assert').ok>): void;
    strict: RequireAssert;
  }

  type EventEmitter = import('node:events').EventEmitter;
  interface AsyncIterator<T, TReturn = undefined, TNext = unknown> extends AsyncIteratorObject<T, TReturn, TNext> {}
  type Stream = import('node:stream').Stream;
  type Readable = import('node:stream').Readable;
  type Writable = import('node:stream').Writable;
  interface ReadableStream extends Readable {}
  interface WritableStream extends EventEmitter {
    writable?: boolean;
    write(chunk: string | Uint8Array, callback?: (error?: Error | null) => void): boolean;
    write(chunk: string, encoding?: BufferEncoding, callback?: (error?: Error | null) => void): boolean;
    end(callback?: () => void): void;
    end(chunk: string | Uint8Array, callback?: () => void): void;
    end(chunk: string, encoding?: BufferEncoding, callback?: () => void): void;
  }
  type ReadWriteStream = import('node:stream').Duplex;
  type ReadStream = (import('node:tty').ReadStream & { isTTY: true }) |
    (ReadableStream & { isTTY?: false; setRawMode?: undefined });
  interface WriteStream extends Writable {
    isTTY?: boolean;
    columns?: number;
    rows?: number;
  }
  type ProcessWriteStream = WriteStream & ((import('node:tty').WriteStream & { isTTY: true }) |
    { isTTY?: false; columns?: undefined; rows?: undefined });
  type Signals = keyof typeof import('node:os').constants.signals;
  type Platform = Process['platform'];
  type WebInstance<T, Marker extends string = 'onmessage'> = Marker extends keyof typeof globalThis ? {} : T;
  type WebExtension<T, Options, Key> = Key extends keyof Options ? {} : T;

  interface ProgressEvent<T extends EventTarget = EventTarget> extends Event {
    readonly target: T;
    readonly lengthComputable: boolean;
    readonly loaded: number;
    readonly total: number;
  }
  interface ProgressEventConstructor {
    readonly prototype: ProgressEvent;
    new(type: string, init?: Fetch.EventInit & {
      lengthComputable?: boolean; loaded?: number; total?: number;
    }): ProgressEvent;
  }
  interface FileReaderStates {
    readonly EMPTY: 0;
    readonly LOADING: 1;
    readonly DONE: 2;
  }
  type FileReaderHandler = ((this: FileReader, event: ProgressEvent<FileReader>) => void) | null;
  interface FileReader extends EventTarget, FileReaderStates {
    readonly readyState: 0 | 1 | 2;
    readonly error: DOMException | null;
    readonly result: string | ArrayBuffer | null;
    onabort: FileReaderHandler;
    onerror: FileReaderHandler;
    onload: FileReaderHandler;
    onloadend: FileReaderHandler;
    onloadstart: FileReaderHandler;
    onprogress: FileReaderHandler;
    abort(): void;
    readAsArrayBuffer(blob: Blob): void;
    readAsBinaryString(blob: Blob): void;
    readAsDataURL(blob: Blob): void;
    readAsText(blob: Blob, encoding?: string): void;
  }
  interface FileReaderConstructor extends FileReaderStates {
    readonly prototype: FileReader;
    new(): FileReader;
  }
  interface FileReaderSync {
    readAsArrayBuffer(blob: Blob): ArrayBuffer;
    readAsBinaryString(blob: Blob): string;
    readAsDataURL(blob: Blob): string;
    readAsText(blob: Blob, encoding?: string): string;
  }
  interface FileReaderSyncConstructor {
    readonly prototype: FileReaderSync;
    new(): FileReaderSync;
  }

  type Immediate = import('node:timers').Immediate;
  type Timeout = import('node:timers').Timeout;

  interface Module {
    id: string;
    filename: string;
    children: Module[];
    loaded: boolean;
    paths: string[];
    exports: any;
    require: NodeRequire;
  }

  interface ErrnoException extends Error {
    code?: string;
    errno?: number;
    path?: string;
    syscall?: string;
  }
}

// TypeScript 5.8 and 5.9 predate the typed array hex decoding API.
interface Uint8ArrayConstructor {
  fromHex(string: string): Uint8Array<ArrayBuffer>;
}

declare namespace WebAssembly {
  interface Module {}
  interface Instance extends NodeJS.WebInstance<{
    readonly exports: Record<string, Function | Memory | { value: unknown } | { length: number }>;
  }> {}
  interface Memory extends NodeJS.WebInstance<{ readonly buffer: ArrayBufferLike }> {
    grow(delta: number): number;
  }
  interface WebAssemblyInstantiatedSource {
    instance: Instance;
    module: Module;
  }
  var Memory: typeof globalThis extends { onmessage: unknown; WebAssembly: { Memory: infer T } } ? T : {
    readonly prototype: Memory;
    new(descriptor: { initial: number; maximum?: number; shared?: boolean }): Memory;
  };
  var Module: typeof globalThis extends { onmessage: unknown; WebAssembly: { Module: infer T } } ? T : {
    readonly prototype: Module;
    new(bytes: ArrayBuffer | ArrayBufferView): Module;
    customSections(module: Module, name: string): ArrayBuffer[];
    exports(module: Module): { name: string; kind: string }[];
    imports(module: Module): { module: string; name: string; kind: string }[];
  };
  var Instance: typeof globalThis extends { onmessage: unknown; WebAssembly: { Instance: infer T } } ? T : {
    readonly prototype: Instance;
    new(module: Module, imports?: Record<string, object>): Instance;
  };
  function validate(bytes: ArrayBuffer | ArrayBufferView): boolean;
  function compile(bytes: ArrayBuffer | ArrayBufferView): Promise<Module>;
  function compileStreaming(source: Response | PromiseLike<Response>): Promise<Module>;
  function instantiate(bytes: ArrayBuffer | ArrayBufferView,
                       imports?: Record<string, object>): Promise<WebAssemblyInstantiatedSource>;
  function instantiate(module: Module, imports?: Record<string, object>): Promise<Instance>;
  function instantiateStreaming(source: Response | PromiseLike<Response>,
                                imports?: Record<string, object>): Promise<WebAssemblyInstantiatedSource>;
}

interface NodeRequireResolve {
  (id: string, options?: { paths?: string[] }): string;
  paths(request: string): string[] | null;
}

interface NodeRequire {
  (id: 'assert' | 'node:assert' | 'assert/strict' | 'node:assert/strict'): NodeJS.RequireAssert;
  <Name extends keyof NodeJS.BuiltinModules>(id: Name): NodeJS.BuiltinModules[Name];
  (id: string): any;
  resolve: NodeRequireResolve;
  cache: Record<string, NodeJS.Module | undefined>;
  main: NodeJS.Module | undefined;
}

interface ErrorConstructor {
  captureStackTrace(targetObject: object, constructorOpt?: Function): void;
  prepareStackTrace?: (error: Error, frames: NodeJS.CallSite[]) => unknown;
  stackTraceLimit: number;
}

interface ImportMeta {
  url: string;
  readonly main: boolean;
  readonly filename: string;
  readonly dirname: string;
  resolve(specifier: string): string;
}

declare var require: NodeRequire;
declare var module: NodeJS.Module;
declare var exports: any;
declare var __dirname: string;
declare var __filename: string;
declare var process: NodeJS.Process;
declare var global: typeof globalThis;

interface Console extends NodeJS.WebInstance<import('node:console').Console> {
  Console: typeof import('node:console').Console;
}

declare var Buffer: BufferConstructor;

interface Buffer<Backing extends ArrayBufferLike = ArrayBufferLike> {
  inspect(): string;
}

interface BufferConstructor {
  readonly prototype: Buffer;
  of(...items: number[]): Buffer;
}

declare module 'node:events' {
  interface EventEmitterOptions {
    captureRejections?: boolean;
  }
  class EventEmitter<Events extends Record<keyof Events, any[]> = Record<string | symbol, any[]>> {
    constructor(options?: EventEmitter.EventEmitterOptions);
  }
}

declare module 'node:stream' {
  function Readable(options?: ReadableOptions & ThisType<Readable>): Readable;
  function Writable(options?: WritableOptions & ThisType<Writable>): Writable;
  function Duplex(options?: DuplexOptions & ThisType<Duplex>): Duplex;
  function Transform(options?: TransformOptions & ThisType<Transform>): Transform;
  function PassThrough(options?: TransformOptions & ThisType<PassThrough>): PassThrough;
  type EventEmitter = NodeJS.EventEmitter;
  const EventEmitter: typeof import('node:events').EventEmitter;
  namespace Readable {
    function wrap(source: NodeJS.EventEmitter, options?: ReadableOptions): Readable;
  }
  class Stream {
    constructor(options?: import('node:events').EventEmitterOptions);
    pipe<T extends NodeJS.WritableStream>(destination: T, options?: { end?: boolean }): T | void;
  }
  type TransformCallback = (error?: Error | null, data?: any) => void;

  type PipelineSource<T> = Readable | Iterable<T> | AsyncIterable<T> |
    import('node:stream/web').TransformStream<any, T> |
    ((options: { signal: AbortSignal }) => Iterable<T> | AsyncIterable<T>);
  type PipelineSourceArgument<S> =
    S extends (...args: any[]) => infer Output ? Output :
    S extends import('node:stream/web').TransformStream ? S['readable'] : S;
  type PipelineDestination<S, R> =
    PipelineSourceArgument<S> extends Iterable<infer T> | AsyncIterable<infer T> ?
      NodeJS.WritableStream | import('node:stream/web').WritableStream<T> |
      import('node:stream/web').TransformStream<T, any> |
      ((source: PipelineSourceArgument<S>, options: { signal: AbortSignal }) => R) : never;
}

declare module 'node:stream/web' {
  interface ReadableWritablePair<R = any, W = any> {
    readable: ReadableStream<R>;
    writable: WritableStream<W>;
  }
}

declare module 'node:stream/iter' {
  const Stream: Readonly<Omit<typeof import('node:stream/iter'),
    'Stream' | 'Broadcast' | 'Share' | 'SyncShare' | 'fromReadable' | 'fromWritable' |
    'toReadable' | 'toReadableSync' | 'toWritable'>>;
  interface DuplexChannel extends AsyncDisposable {
    readonly writer: Writer;
    readonly readable: AsyncIterable<Uint8Array[]>;
  }
}

declare module 'node:buffer' {
  type Buffer<Backing extends ArrayBufferLike = ArrayBufferLike> = globalThis.Buffer<Backing>;
  const Buffer: BufferConstructor;
  const constants: { readonly MAX_LENGTH: number; readonly MAX_STRING_LENGTH: number };
}

declare module 'node:process' {
  export = process;
}

declare module 'node:path' {
  interface ParsedPath { dir: string; root: string; base: string; name: string; ext: string }
  const sep: '/' | '\\';
  const delimiter: ':' | ';';
  const posix: typeof import('node:path');
  const win32: typeof import('node:path');
}

declare module 'node:fs' {
  type Mode = number | string;
  type PathOrFileDescriptor = PathLike | number;
  type MakeDirectoryOptions = Extract<Parameters<typeof import('node:fs/promises').mkdir>[1], object>;
  type RmOptions = NonNullable<Parameters<typeof import('node:fs/promises').rm>[1]>;
  type NoParamCallback = (err: NodeJS.ErrnoException | null) => void;
  type WatchEventType = 'rename' | 'change';
  type WatchListener<T> = (event: WatchEventType, filename: T | null) => void;
  interface Dir {
    entries: Dir[typeof Symbol.asyncIterator];
  }
  class ReadStream {
    constructor(...args: Parameters<typeof createReadStream>);
  }
  class WriteStream {
    constructor(...args: Parameters<typeof createWriteStream>);
    destroySoon: WriteStream['end'];
  }
  type PathLike = string | Buffer | URL;
  interface ObjectEncodingOptions {
    encoding?: BufferEncoding | null;
  }
  type EncodingOption = BufferEncoding | ObjectEncodingOptions | null;
  type BufferEncodingOption = 'buffer' | { encoding: 'buffer' };
  namespace symlink {
    type Type = 'dir' | 'file' | 'junction';
  }
  type WriteFileOptions = BufferEncoding | null | (ObjectEncodingOptions & {
    flag?: string;
    mode?: number | string;
    flush?: boolean;
    signal?: AbortSignal;
  });
  type BigIntStats = {
    [Key in keyof Stats]: Stats[Key] extends number ? bigint : Stats[Key];
  } & {
    atimeNs: bigint;
    mtimeNs: bigint;
    ctimeNs: bigint;
    birthtimeNs: bigint;
  };
  type BigIntStatsFs = {
    [Key in keyof StatFs]: StatFs[Key] extends number ? bigint : StatFs[Key];
  };
  const constants: Readonly<Record<string, number>>;
}

declare module 'node:fs/promises' {
  const constants: typeof import('node:fs').constants;
  interface FileHandle {
    readonly fd: number;
  }
}

declare module 'node:child_process' {
  interface ChildProcess {
    stdio: [this['stdin'], this['stdout'], this['stderr'], ...(NodeJS.ReadWriteStream | null | undefined)[]];
  }
  type StdioOptions = 'pipe' | 'ignore' | 'inherit' | 'overlapped' |
    readonly ('pipe' | 'ignore' | 'inherit' | 'overlapped' | 'ipc' | NodeJS.Stream | number | null | undefined)[];
  interface SpawnOptionsWithoutStdio extends SpawnOptions {
    stdio?: 'pipe' | 'overlapped' | null;
  }
  interface ExecException extends Error {
    code?: number | string;
    killed?: boolean;
    signal?: NodeJS.Signals | null;
    cmd?: string;
  }
  type ChildProcessWithoutNullStreams = ChildProcess & {
    stdin: import('node:stream').Writable;
    stdout: import('node:stream').Readable;
    stderr: import('node:stream').Readable;
  };
}

declare module 'node:util' {
  interface DebouncedFunction<Args extends unknown[], Result> {
    (...args: Args): Promise<Result>;
    cancel(reason?: unknown): void;
    flush(): void;
    readonly pending: Promise<Result> | null;
    readonly pendingCount: number;
    ref(): this;
    unref(): this;
  }
  interface DebugLogger {
    (...args: any[]): void;
    readonly enabled: boolean;
  }
  namespace inspect {
    const styles: Record<string, string | ((value: string) => string)>;
  }
  interface MIMEParams {
    toJSON(): string;
  }
  type ParseArgsToken =
    | { kind: 'option'; index: number; name: string; rawName: string;
        value: string | undefined; inlineValue: boolean | undefined }
    | { kind: 'positional'; index: number; value: string }
    | { kind: 'option-terminator'; index: number };
  type ParseArgType<Option> = Option extends { type: 'string' } ? string :
    Option extends { type: 'boolean' } ? boolean : string | boolean;
  type ParseArgValue<Option> = Option extends { multiple: true } ? ParseArgType<Option>[] : ParseArgType<Option>;
  type DefaultedOptions<Options> = {
    [K in keyof Options]-?: Options[K] extends { default: ParseArgValue<Options[K]> } ? K : never;
  }[keyof Options];
  type ParseArgsValues<Options> = {
    -readonly [K in DefaultedOptions<Options>]: ParseArgValue<Options[K]>;
  } & {
    -readonly [K in Exclude<keyof Options, DefaultedOptions<Options>>]?: ParseArgValue<Options[K]>;
  };
}

declare module 'node:async_hooks' {
  interface RunScope extends Disposable {}
  class AsyncLocalStorage<Store = unknown> {
    readonly name: string;
  }
}

declare module 'node:http' {
  interface OutgoingMessage {
    getRawHeaderNames(): string[];
  }
  type OutgoingHttpHeader = number | string | readonly string[];
  type OutgoingHttpHeaders = Record<string, OutgoingHttpHeader | undefined>;
  interface IncomingHttpHeaders extends NodeJS.Fetch.IncomingHttpHeaders {
    accept?: string;
    'accept-encoding'?: string;
    'accept-language'?: string;
    authorization?: string;
    'cache-control'?: string;
    connection?: string;
    'content-encoding'?: string;
    'content-length'?: string;
    'content-type'?: string;
    cookie?: string;
    host?: string;
    location?: string;
    origin?: string;
    referer?: string;
    'set-cookie'?: string[];
    'user-agent'?: string;
  }
  type RequestOptions = ClientRequestArgs;
  class ServerResponse<Request extends IncomingMessage = IncomingMessage> {
    constructor(req: Request, options?: Pick<ServerOptions, 'highWaterMark' | 'rejectNonStandardBodyWrites'>);
    req: Request;
  }
  type RequestListener<Request extends typeof IncomingMessage = typeof IncomingMessage,
                       Response extends new (req: InstanceType<Request>) => ServerResponse = typeof ServerResponse> =
    (req: InstanceType<Request>, res: InstanceType<Response> & ServerResponse<InstanceType<Request>>) => void;
  class IncomingMessage {
    constructor(socket: import('node:net').Socket);
    headers: IncomingHttpHeaders;
    headersDistinct: NodeJS.Dict<string[]>;
    trailers: IncomingHttpHeaders;
    trailersDistinct: NodeJS.Dict<string[]>;
  }
}

declare module 'node:http2' {
  class Http2ServerRequest {
    constructor(stream: ServerHttp2Stream, headers: IncomingHttpHeaders,
                options: import('node:stream').ReadableOptions | undefined, rawHeaders: readonly string[]);
  }
  class Http2ServerResponse {
    constructor(stream: ServerHttp2Stream, options?: import('node:events').EventEmitterOptions);
  }
  interface ServerHttp2Stream {
    session: ServerHttp2Session | undefined;
  }
  interface ClientHttp2Stream {
    session: ClientHttp2Session | undefined;
  }
  type SessionOptions = Omit<ClientSessionOptions, keyof import('node:tls').SecureContextOptions>;
  type SecureClientSessionOptions = ClientSessionOptions;
  type ClientSessionRequestOptions = NonNullable<Parameters<ClientHttp2Session['request']>[1]>;
  interface IncomingHttpStatusHeader {
    ':status'?: number;
  }
  interface IncomingHttpHeaders extends IncomingHttpStatusHeader {
    [name: string]: string | string[] | number | undefined;
    ':method'?: string;
    ':path'?: string;
    ':authority'?: string;
    ':scheme'?: string;
    'set-cookie'?: string[];
  }
  type OutgoingHttpHeaders = import('node:http').OutgoingHttpHeaders;
}

declare module 'node:https' {
  type ServerOptions<Request extends typeof import('node:http').IncomingMessage = typeof import('node:http').IncomingMessage,
                     Response extends new (req: InstanceType<Request>) => import('node:http').ServerResponse =
                       typeof import('node:http').ServerResponse> =
    import('node:http').ServerOptions<Request, Response> & import('node:tls').TlsOptions;
  type RequestOptions = import('node:http').RequestOptions & import('node:tls').ConnectionOptions;
}

declare module 'node:net' {
  function Server(listener?: (socket: Socket) => void): Server;
  function Server(options: ServerOpts, listener?: (socket: Socket) => void): Server;
  type LookupFunction = (hostname: string, options: import('node:dns').LookupOptions,
    callback: (err: NodeJS.ErrnoException | null, address: string | import('node:dns').LookupAddress[],
               family?: number) => void) => void;
  namespace SocketAddress {
    function isSocketAddress(value: unknown): value is SocketAddress;
  }
  type AddressInfo = Extract<ReturnType<Server['address']>, object>;
  type TcpSocketConnectOpts = ConnectOptions & { port: number | string };
  type IpcSocketConnectOpts = ConnectOptions & { path: string };
  type SocketConnectOpts = TcpSocketConnectOpts | IpcSocketConnectOpts;
  type TcpNetConnectOpts = SocketConstructorOpts & TcpSocketConnectOpts & { timeout?: number };
  type IpcNetConnectOpts = SocketConstructorOpts & IpcSocketConnectOpts & { timeout?: number };
  type NetConnectOpts = TcpNetConnectOpts | IpcNetConnectOpts;
  interface SocketAddress {
    toJSON(): Pick<SocketAddress, 'address' | 'port' | 'family' | 'flowlabel'>;
  }
  class BoundSocket<Path extends string = never> {
    address: () => [Path] extends [never] ? AddressInfo : string;
  }
}

declare module 'node:worker_threads' {
  interface MessagePort {
    onmessage: ((this: MessagePort, event: MessageEvent) => void) | null;
    onmessageerror: ((this: MessagePort, event: MessageEvent) => void) | null;
  }
  interface BroadcastChannel {
    readonly name: string;
    onmessage: ((this: BroadcastChannel, event: MessageEvent) => void) | null;
    onmessageerror: ((this: BroadcastChannel, event: MessageEvent) => void) | null;
  }
  type Transferable = NonNullable<WorkerOptions['transferList']>[number];
  type TransferListItem = Transferable;
}

declare module 'node:zlib' {
  interface ZipBuffer extends Iterable<[string, ZipEntry]> {}
  type ZlibOptions = Options;
}

declare module 'node:test' {
  type TestFunction = (context: TestContext, done: (error?: Error) => void) => unknown;
  interface MockFunctionContext<Fn extends (...args: any[]) => unknown = (...args: any[]) => unknown> {
    readonly calls: {
      arguments: Parameters<Fn>;
      result: ReturnType<Fn> | undefined;
      error: unknown;
      stack: Error;
      target: Function | undefined;
      this: unknown;
    }[];
  }
  const mock: MockTracker;
}

declare module 'node:module' {
  interface Module extends NodeJS.Module {}
  class Module {
    constructor(id?: string, parent?: NodeJS.Module | null);
  }
}

declare module 'node:crypto' {
  function Certificate(): Certificate;
  type BinaryToTextEncoding = 'base64' | 'base64url' | 'hex';
  type CipherGCMTypes = 'aes-128-gcm' | 'aes-192-gcm' | 'aes-256-gcm';
  type BinaryLike = string | NodeJS.ArrayBufferView;
  type KeyLike = BinaryLike | KeyObject;
  type SignPrivateKeyInput = Extract<Parameters<Sign['sign']>[0], { key: unknown }>;
  type SignKeyObjectInput = SignPrivateKeyInput & { key: KeyObject };
  type RsaPublicKey = Extract<Parameters<typeof publicEncrypt>[0], { padding?: number }> & { key: KeyLike };
  type RsaPrivateKey = Extract<Parameters<typeof privateDecrypt>[0], { padding?: number }> & {
    key: KeyLike | URL;
    passphrase?: BinaryLike;
  };
  type Encoding = BufferEncoding | 'buffer';
  interface DiffieHellmanGroup extends Omit<DiffieHellman, 'setPublicKey' | 'setPrivateKey'> {}
  interface JsonWebKey {
    kty?: string;
    [key: string]: unknown;
  }
  interface KeyExportOptions {
    format?: string;
    type?: string;
    cipher?: string;
    passphrase?: BinaryLike;
  }
  interface KeyPairRequirements {
    rsa: { modulusLength: number };
    'rsa-pss': { modulusLength: number };
    dsa: { modulusLength: number };
    ec: { namedCurve: string };
    dh: { group: string } | { prime: Buffer } | { primeLength: number };
  }
  type ExportedKey<Options> = Options extends { format: 'pem' } ? string :
    Options extends { format: 'jwk' } ? JsonWebKey :
    Options extends { format: 'der' | 'raw-public' | 'raw-private' | 'raw-secret' | 'raw-seed' } ? Buffer :
    Options extends object ? string | Buffer | JsonWebKey : KeyObject;
  type KeyPair<Options> = {
    publicKey: Options extends { publicKeyEncoding: infer E } ? ExportedKey<E> : KeyObject;
    privateKey: Options extends { privateKeyEncoding: infer E } ? ExportedKey<E> : KeyObject;
  };
}

declare module 'node:diagnostics_channel' {
  interface RunStoresScope extends Disposable {}
  interface BoundedChannelScope extends Disposable {}
  interface TracingChannelCollection {
    start: Channel;
    end: Channel;
    asyncStart: Channel;
    asyncEnd: Channel;
    error: Channel;
  }
  type TracingChannelSubscribers<Context> = {
    [Event in keyof TracingChannelCollection]?: (message: Context, name: string | symbol) => void;
  };
  interface TracingChannel<Context = Record<string, any>> extends TracingChannelCollection {}
}

declare module 'node:dgram' {
  type RemoteInfo = import('node:net').AddressInfo & {
    size: number;
  }
}

declare module 'node:dns' {
  interface RecordWithTtl { address: string; ttl: number }
  interface CaaRecord {
    critical: number;
    [tag: string]: string | number;
  }
  type MxRecord = Awaited<ReturnType<typeof import('node:dns/promises').resolveMx>>[number];
  type NaptrRecord = Awaited<ReturnType<typeof import('node:dns/promises').resolveNaptr>>[number];
  type SoaRecord = Awaited<ReturnType<typeof import('node:dns/promises').resolveSoa>>;
  type TlsaRecord = Awaited<ReturnType<typeof import('node:dns/promises').resolveTlsa>>[number];
  type AnyRecord =
    | ({ type: 'A' | 'AAAA' } & RecordWithTtl)
    | { type: 'CNAME' | 'NS' | 'PTR'; value: string }
    | ({ type: 'CAA' } & CaaRecord)
    | ({ type: 'MX' } & MxRecord)
    | ({ type: 'NAPTR' } & NaptrRecord)
    | ({ type: 'SOA' } & SoaRecord)
    | ({ type: 'SRV' } & SrvRecord)
    | ({ type: 'TLSA' } & TlsaRecord)
    | { type: 'TXT'; entries: string[] };
  type LookupAddress = Extract<Awaited<ReturnType<typeof import('node:dns/promises').lookup>>, { address: string }>;
  type SrvRecord = Awaited<ReturnType<typeof import('node:dns/promises').resolveSrv>>[number];
}

declare module 'node:inspector' {
  interface InspectorConsole extends Pick<import('node:console').Console,
    'debug' | 'error' | 'info' | 'log' | 'warn' | 'dir' | 'dirxml' | 'table' | 'trace' |
    'group' | 'groupCollapsed' | 'groupEnd' | 'clear' | 'count' | 'countReset' | 'assert' |
    'time' | 'timeLog' | 'timeEnd'> {
    profile(label?: string): void;
    profileEnd(label?: string): void;
    timeStamp(label?: string): void;
    context(name?: string): Omit<InspectorConsole, 'context'>;
  }
  const console: InspectorConsole;
}

declare module 'node:inspector/promises' {
  const console: typeof import('node:inspector').console;
  interface Profile {
    nodes: { id: number; callFrame: object; children?: number[] }[];
    startTime: number;
    endTime: number;
    samples?: number[];
    timeDeltas?: number[];
  }
}

declare module 'node:os' {
  type SignalConstants = typeof constants.signals;
  type CpuInfo = ReturnType<typeof cpus>[number];
  type NetworkInterfaceInfo = NonNullable<ReturnType<typeof networkInterfaces>[string]>[number];
}

declare module 'node:cluster' {
  interface Worker {
    destroy: Worker['kill'];
  }
}

declare module 'node:perf_hooks' {
  class PerformanceMark {
    constructor(...args: Parameters<Performance['mark']>);
  }
  interface PerformanceEntry {
    toJSON(): Pick<PerformanceEntry, 'name' | 'entryType' | 'startTime' | 'duration'>;
  }
  interface PerformanceResourceTiming {
    toJSON: () => Omit<PerformanceResourceTiming, 'toJSON'>;
  }
}

declare module 'node:querystring' {
  type ParsedUrlQuery = ReturnType<typeof parse>;
}

declare module 'node:repl' {
  function isValidSyntax(input: string): boolean;
  const REPL_MODE_SLOPPY: unique symbol;
  const REPL_MODE_STRICT: unique symbol;
  class Recoverable extends SyntaxError {
    constructor(err: unknown);
    err: unknown;
  }
  function writer(value: unknown): string;
  namespace writer {
    let options: import('node:util').InspectOptions;
  }
  type ReplOptions = Extract<NonNullable<Parameters<typeof start>[0]>, object>;
  class REPLServer {
    constructor(options?: Parameters<typeof start>[0]);
  }
  interface REPLCommand {
    help?: string;
    action(this: REPLServer, input: string): void;
  }
}

declare module 'node:tls' {
  type SecureVersion = 'TLSv1' | 'TLSv1.1' | 'TLSv1.2' | 'TLSv1.3';
  type TLSSocketOptions = NonNullable<ConstructorParameters<typeof TLSSocket>[1]>;
  interface KeyObject {
    pem: string | Buffer;
    passphrase?: string;
  }
  interface PxfObject {
    buf: string | Buffer;
    passphrase?: string;
  }
  interface Certificate {
    CN: string;
    [key: string]: string | string[];
  }
  interface PeerCertificate {
    subject: Certificate;
    issuer: Certificate;
    subjectaltname?: string;
    infoAccess?: Record<string, string[]>;
    valid_from: string;
    valid_to: string;
    serialNumber: string;
    fingerprint: string;
    fingerprint256: string;
    fingerprint512: string;
    raw: Buffer;
    pubkey?: Buffer;
    ca: boolean;
    bits?: number;
    modulus?: string;
    exponent?: string;
    ext_key_usage?: string[];
  }
  interface DetailedPeerCertificate extends PeerCertificate {
    issuerCertificate: DetailedPeerCertificate;
  }
  type EmptyPeerCertificate = { [K in keyof DetailedPeerCertificate]?: never };
}

declare module 'node:url' {
  interface Url {
    parse(url: string, parseQueryString?: boolean, slashesDenoteHost?: boolean): this;
    format(): string;
    resolve(relative: string): string;
    resolveObject(relative: string | Url): Url;
  }
  interface UrlWithParsedQuery extends Url {
    href: string;
    query: import('node:querystring').ParsedUrlQuery;
  }
  interface UrlWithStringQuery extends Url {
    href: string;
    query: string | null;
  }
  type UrlObject = Partial<Omit<Url, 'port' | 'query' | 'parse' | 'format' | 'resolve' | 'resolveObject'>> & {
    port?: string | number | null;
    query?: string | import('node:querystring').ParsedUrlQuery | null;
  };
}

declare module 'node:vfs' {
  interface VirtualFileSystem extends Disposable {}
  interface VirtualFileHandle extends Disposable, AsyncDisposable, Pick<import('node:fs/promises').FileHandle,
    'readFile' | 'writeFile' | 'appendFile' | 'stat' | 'truncate' | 'chmod' | 'chown' |
    'utimes' | 'datasync' | 'sync' | 'close'> {
    readonly path: string;
    readonly flags: string | number;
    readonly mode: number;
    readonly closed: boolean;
    position: number;
    read(buffer: Buffer, offset: number, length: number, position: number | null):
      Promise<{ bytesRead: number; buffer: Buffer }>;
    readSync(buffer: Buffer, offset: number, length: number, position: number | null): number;
    write(buffer: Buffer, offset: number, length: number, position: number | null):
      Promise<{ bytesWritten: number; buffer: Buffer }>;
    writeSync(buffer: Buffer, offset: number, length: number, position: number | null): number;
    readFileSync(options?: BufferEncoding | import('node:fs').ObjectEncodingOptions): string | Buffer;
    writeFileSync(data: string | Buffer, options?: import('node:fs').WriteFileOptions): void;
    statSync(options?: { bigint?: false }): import('node:fs').Stats;
    statSync(options: { bigint: true }): import('node:fs').BigIntStats;
    truncateSync(len?: number): void;
    chmodSync(mode: number): void;
    utimesSync(atime: number, mtime: number): void;
    closeSync(): void;
  }
  interface VirtualProvider extends Pick<typeof import('node:fs'),
    'lstatSync' | 'mkdirSync' | 'rmdirSync' | 'unlinkSync' |
    'renameSync' | 'lchownSync' | 'readFileSync' | 'writeFileSync' | 'appendFileSync' |
    'existsSync' | 'copyFileSync' | 'realpathSync' | 'accessSync' | 'linkSync' |
    'readlinkSync' | 'symlinkSync' | 'unwatchFile'>, Pick<typeof import('node:fs/promises'),
    'stat' | 'lstat' | 'readdir' | 'mkdir' | 'rmdir' | 'unlink' | 'rename' | 'readFile' |
    'writeFile' | 'appendFile' | 'copyFile' | 'realpath' | 'access' | 'link' | 'readlink' | 'symlink'> {
    get readonly(): boolean;
    get supportsSymlinks(): boolean;
    get supportsWatch(): boolean;
    open(path: string, flags: string | number, mode?: number): Promise<VirtualFileHandle>;
    // Custom providers supply the synchronous primitives. The base methods
    // throw ERR_METHOD_NOT_IMPLEMENTED and have no default result.
    openSync(path: string, flags: string | number, mode?: number): unknown;
    statSync(path: string, options?: import('node:fs').StatOptions): unknown;
    readdirSync(path: string, options?: object): unknown;
    exists(path: string): Promise<boolean>;
    watch(path: string, options?: { interval?: number; recursive?: boolean }): import('node:fs').FSWatcher;
    watchAsync(path: string, options?: { interval?: number; recursive?: boolean; signal?: AbortSignal }):
      AsyncIterable<{ eventType: string; filename: string | Buffer | null }>;
    watchFile(path: string, options?: { interval?: number; persistent?: boolean },
              listener?: (curr: import('node:fs').Stats, prev: import('node:fs').Stats) => void):
      import('node:fs').StatWatcher;
  }
  interface MemoryProvider extends Pick<typeof import('node:fs'),
    'chmodSync' | 'lchmodSync' | 'chownSync' | 'utimesSync' | 'lutimesSync'> {
    openSync(path: string, flags: string | number, mode?: number): VirtualFileHandle;
    statSync: typeof import('node:fs').statSync;
    readdirSync: typeof import('node:fs').readdirSync;
  }
  interface ComposableProvider extends Pick<typeof import('node:fs'),
    'chmodSync' | 'lchmodSync' | 'chownSync' | 'utimesSync' | 'lutimesSync'> {
    openSync(path: string, flags: string | number, mode?: number): VirtualFileHandle;
    statSync: typeof import('node:fs').statSync;
    readdirSync: typeof import('node:fs').readdirSync;
  }
  interface RealFSProvider extends Pick<typeof import('node:fs'), 'lchmodSync'> {
    openSync(path: string, flags: string | number, mode?: number): VirtualFileHandle;
    statSync: typeof import('node:fs').statSync;
    readdirSync: typeof import('node:fs').readdirSync;
  }
  interface ZipProvider {
    openSync(path: string, flags: string | number, mode?: number): VirtualFileHandle;
    statSync: typeof import('node:fs').statSync;
    readdirSync: typeof import('node:fs').readdirSync;
    close(): Promise<void>;
    closeSync(): void;
  }
}

declare module 'node:vm' {
  interface Script {
    readonly cachedData?: Buffer;
    readonly cachedDataProduced?: boolean;
  }
  interface Context {
    [key: string]: unknown;
  }
}
