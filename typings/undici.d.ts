// Generated from Undici by tools/dep_updaters/update-undici-types.mjs.
// See deps/undici/LICENSE.
declare namespace NodeJS.Fetch {
  type AutocompletePrimitiveBaseType<T> =
    T extends string ? string
      : T extends number ? number
        : T extends boolean ? boolean
          : never

  type Autocomplete<T> = T | (AutocompletePrimitiveBaseType<T> & Record<never, never>)

  type IncomingHttpHeaders = Record<string, string | string[] | undefined>

  type OutgoingHttpHeaders = Record<string, number | string | string[] | undefined>

  type HeaderNames = Autocomplete<
    | 'Accept'
    | 'Accept-CH'
    | 'Accept-Charset'
    | 'Accept-Encoding'
    | 'Accept-Language'
    | 'Accept-Patch'
    | 'Accept-Post'
    | 'Accept-Ranges'
    | 'Access-Control-Allow-Credentials'
    | 'Access-Control-Allow-Headers'
    | 'Access-Control-Allow-Methods'
    | 'Access-Control-Allow-Origin'
    | 'Access-Control-Expose-Headers'
    | 'Access-Control-Max-Age'
    | 'Access-Control-Request-Headers'
    | 'Access-Control-Request-Method'
    | 'Age'
    | 'Allow'
    | 'Alt-Svc'
    | 'Alt-Used'
    | 'Authorization'
    | 'Cache-Control'
    | 'Clear-Site-Data'
    | 'Connection'
    | 'Content-Disposition'
    | 'Content-Encoding'
    | 'Content-Language'
    | 'Content-Length'
    | 'Content-Location'
    | 'Content-Range'
    | 'Content-Security-Policy'
    | 'Content-Security-Policy-Report-Only'
    | 'Content-Type'
    | 'Cookie'
    | 'Cross-Origin-Embedder-Policy'
    | 'Cross-Origin-Opener-Policy'
    | 'Cross-Origin-Resource-Policy'
    | 'Date'
    | 'Device-Memory'
    | 'ETag'
    | 'Expect'
    | 'Expect-CT'
    | 'Expires'
    | 'Forwarded'
    | 'From'
    | 'Host'
    | 'If-Match'
    | 'If-Modified-Since'
    | 'If-None-Match'
    | 'If-Range'
    | 'If-Unmodified-Since'
    | 'Keep-Alive'
    | 'Last-Modified'
    | 'Link'
    | 'Location'
    | 'Max-Forwards'
    | 'Origin'
    | 'Permissions-Policy'
    | 'Priority'
    | 'Proxy-Authenticate'
    | 'Proxy-Authorization'
    | 'Range'
    | 'Referer'
    | 'Referrer-Policy'
    | 'Retry-After'
    | 'Sec-Fetch-Dest'
    | 'Sec-Fetch-Mode'
    | 'Sec-Fetch-Site'
    | 'Sec-Fetch-User'
    | 'Sec-Purpose'
    | 'Sec-WebSocket-Accept'
    | 'Server'
    | 'Server-Timing'
    | 'Service-Worker-Navigation-Preload'
    | 'Set-Cookie'
    | 'SourceMap'
    | 'Strict-Transport-Security'
    | 'TE'
    | 'Timing-Allow-Origin'
    | 'Trailer'
    | 'Transfer-Encoding'
    | 'Upgrade'
    | 'Upgrade-Insecure-Requests'
    | 'User-Agent'
    | 'Vary'
    | 'Via'
    | 'WWW-Authenticate'
    | 'X-Content-Type-Options'
    | 'X-Frame-Options'
  >

  type IANARegisteredMimeType = Autocomplete<
    | 'audio/aac'
    | 'video/x-msvideo'
    | 'image/avif'
    | 'video/av1'
    | 'application/octet-stream'
    | 'image/bmp'
    | 'text/css'
    | 'text/csv'
    | 'application/vnd.ms-fontobject'
    | 'application/epub+zip'
    | 'image/gif'
    | 'application/gzip'
    | 'text/html'
    | 'image/x-icon'
    | 'text/calendar'
    | 'image/jpeg'
    | 'text/javascript'
    | 'application/json'
    | 'application/ld+json'
    | 'audio/x-midi'
    | 'audio/mpeg'
    | 'video/mp4'
    | 'video/mpeg'
    | 'audio/ogg'
    | 'video/ogg'
    | 'application/ogg'
    | 'audio/opus'
    | 'font/otf'
    | 'application/pdf'
    | 'image/png'
    | 'application/rtf'
    | 'image/svg+xml'
    | 'image/tiff'
    | 'video/mp2t'
    | 'font/ttf'
    | 'text/plain'
    | 'application/wasm'
    | 'video/webm'
    | 'audio/webm'
    | 'image/webp'
    | 'font/woff'
    | 'font/woff2'
    | 'application/xhtml+xml'
    | 'application/xml'
    | 'application/zip'
    | 'video/3gpp'
    | 'video/3gpp2'
    | 'model/gltf+json'
    | 'model/gltf-binary'
  >

  type KnownHeaderValues = {
    'content-type': IANARegisteredMimeType
  }

  type HeaderRecord = {
    [K in HeaderNames | Lowercase<HeaderNames>]?: Lowercase<K> extends keyof KnownHeaderValues
      ? KnownHeaderValues[Lowercase<K>]
      : string
  }

  type RequestInfo = string | URL | Request

  type BodyInit =
    | ArrayBuffer
    | AsyncIterable<Uint8Array>
    | Blob
    | FormData
    | Iterable<Uint8Array>
    | ArrayBufferView
    | URLSearchParams
    | null
    | string

  interface BodyMixin {
    readonly body: globalThis.ReadableStream | null
    readonly bodyUsed: boolean
    readonly arrayBuffer: () => Promise<ArrayBuffer>
    readonly blob: () => Promise<Blob>
    readonly bytes: () => Promise<Uint8Array>
    readonly formData: () => Promise<FormData>
    readonly json: () => Promise<unknown>
    readonly text: () => Promise<string>
    readonly textStream: () => globalThis.ReadableStream<string>
  }

  interface SpecIterator<T, TReturn = any, TNext = undefined> {
    next(...args: [] | [TNext]): IteratorResult<T, TReturn>;
  }

  interface SpecIteratorObject<T, TReturn = undefined, TNext = unknown> extends SpecIterator<T, TReturn, TNext> {
    [Symbol.iterator](): SpecIteratorObject<T, TReturn, TNext>;
    map<U>(callbackfn: (value: T, index: number) => U): SpecIteratorObject<U>;
    filter<S extends T>(predicate: (value: T, index: number) => value is S): SpecIteratorObject<S>;
    filter(predicate: (value: T, index: number) => unknown): SpecIteratorObject<T>;
    take(limit: number): SpecIteratorObject<T>;
    drop(count: number): SpecIteratorObject<T>;
    flatMap<U>(callbackfn: (value: T, index: number) => Iterator<U> | Iterable<U>): SpecIteratorObject<U>;
    reduce(callbackfn: (previousValue: T, currentValue: T, currentIndex: number) => T): T;
    reduce(callbackfn: (previousValue: T, currentValue: T, currentIndex: number) => T, initialValue: T): T;
    reduce<U>(callbackfn: (previousValue: U, currentValue: T, currentIndex: number) => U, initialValue: U): U;
    toArray(): T[];
    forEach(callbackfn: (value: T, index: number) => void): void;
    some(predicate: (value: T, index: number) => unknown): boolean;
    every(predicate: (value: T, index: number) => unknown): boolean;
    find<S extends T>(predicate: (value: T, index: number) => value is S): S | undefined;
    find(predicate: (value: T, index: number) => unknown): T | undefined;
    readonly [Symbol.toStringTag]: string;
  }

  interface SpecIterableIterator<T> extends SpecIteratorObject<T> {
    [Symbol.iterator](): SpecIterableIterator<T>;
  }

  interface SpecIterable<T> {
    [Symbol.iterator](): SpecIterableIterator<T>;
  }

  type HeadersInit = [string, string][] | HeaderRecord | Headers

  interface Headers extends SpecIterable<[string, string]> {
    readonly append: (name: string, value: string) => void
    readonly delete: (name: string) => void
    readonly get: (name: string) => string | null
    readonly has: (name: string) => boolean
    readonly set: (name: string, value: string) => void
    readonly getSetCookie: () => string[]
    readonly forEach: (
      callbackfn: (value: string, key: string, iterable: Headers) => void,
      thisArg?: unknown
    ) => void
    readonly keys: () => SpecIterableIterator<string>
    readonly values: () => SpecIterableIterator<string>
    readonly entries: () => SpecIterableIterator<[string, string]>
    readonly [Symbol.iterator]: () => SpecIterableIterator<[string, string]>
  }
  interface HeadersConstructor {
    readonly prototype: Headers
    new (init?: HeadersInit): Headers
  }

  type RequestCache =
    | 'default'
    | 'force-cache'
    | 'no-cache'
    | 'no-store'
    | 'only-if-cached'
    | 'reload'

  type RequestCredentials = 'omit' | 'include' | 'same-origin'

  type RequestDestination =
    | ''
    | 'audio'
    | 'audioworklet'
    | 'document'
    | 'embed'
    | 'font'
    | 'image'
    | 'manifest'
    | 'object'
    | 'paintworklet'
    | 'report'
    | 'script'
    | 'sharedworker'
    | 'style'
    | 'track'
    | 'video'
    | 'worker'
    | 'xslt'

  interface RequestInit {
    body?: BodyInit | null
    cache?: RequestCache
    credentials?: RequestCredentials
    dispatcher?: object
    duplex?: RequestDuplex
    headers?: HeadersInit
    integrity?: string
    keepalive?: boolean
    method?: string
    mode?: RequestMode
    redirect?: RequestRedirect
    referrer?: string
    referrerPolicy?: ReferrerPolicy
    signal?: AbortSignal | null
    window?: null
  }

  type ReferrerPolicy =
    | ''
    | 'no-referrer'
    | 'no-referrer-when-downgrade'
    | 'origin'
    | 'origin-when-cross-origin'
    | 'same-origin'
    | 'strict-origin'
    | 'strict-origin-when-cross-origin'
    | 'unsafe-url'

  type RequestMode = 'cors' | 'navigate' | 'no-cors' | 'same-origin'

  type RequestRedirect = 'error' | 'follow' | 'manual'

  type RequestDuplex = 'half'

  interface Request extends BodyMixin {
    readonly cache: RequestCache
    readonly credentials: RequestCredentials
    readonly destination: RequestDestination
    readonly headers: Headers
    readonly integrity: string
    readonly method: string
    readonly mode: RequestMode
    readonly redirect: RequestRedirect
    readonly referrer: string
    readonly referrerPolicy: ReferrerPolicy
    readonly url: string
    readonly keepalive: boolean
    readonly signal: AbortSignal
    readonly duplex: RequestDuplex
    clone (): Request
  }
  interface RequestConstructor {
    readonly prototype: Request
    new (input: RequestInfo, init?: RequestInit): Request
  }

  interface ResponseInit {
    readonly status?: number
    readonly statusText?: string
    readonly headers?: HeadersInit
  }

  type ResponseType =
    | 'basic'
    | 'cors'
    | 'default'
    | 'error'
    | 'opaque'
    | 'opaqueredirect'

  type ResponseRedirectStatus = 301 | 302 | 303 | 307 | 308

  interface Response extends BodyMixin {
    readonly headers: Headers
    readonly ok: boolean
    readonly status: number
    readonly statusText: string
    readonly type: ResponseType
    readonly url: string
    readonly redirected: boolean
    clone (): Response
  }
  interface ResponseConstructor {
    readonly prototype: Response
    new (body?: BodyInit, init?: ResponseInit): Response
    error (): Response
    json (data: any, init?: ResponseInit): Response
    redirect (url: string | URL, status?: ResponseRedirectStatus): Response
  }

  type FormDataEntryValue = string | File

  interface FormData {
    append (name: string, value: unknown, fileName?: string): void
    set (name: string, value: unknown, fileName?: string): void
    get (name: string): FormDataEntryValue | null
    getAll (name: string): FormDataEntryValue[]
    has (name: string): boolean
    delete (name: string): void
    forEach (
      callbackfn: (value: FormDataEntryValue, key: string, iterable: FormData) => void,
      thisArg?: unknown
    ): void
    keys (): SpecIterableIterator<string>
    values (): SpecIterableIterator<FormDataEntryValue>
    entries (): SpecIterableIterator<[string, FormDataEntryValue]>
    [Symbol.iterator] (): SpecIterableIterator<[string, FormDataEntryValue]>
    readonly [Symbol.toStringTag]: string
  }
  interface FormDataConstructor {
    readonly prototype: FormData
    new (): FormData
  }

  interface EventInit {
    bubbles?: boolean
    cancelable?: boolean
    composed?: boolean
  }

  interface EventListenerOptions {
    capture?: boolean
  }

  interface AddEventListenerOptions extends EventListenerOptions {
    once?: boolean
    passive?: boolean
    signal?: AbortSignal
  }

  type EventListenerOrEventListenerObject = EventListener | EventListenerObject

  interface EventListenerObject {
    handleEvent (object: Event): void
  }

  interface EventListener {
    (evt: Event): void
  }

  type BinaryType = 'blob' | 'arraybuffer'

  interface WebSocketEventMap {
    close: CloseEvent
    error: ErrorEvent
    message: MessageEvent
    open: Event
  }

  interface WebSocket extends EventTarget {
    binaryType: BinaryType

    readonly bufferedAmount: number
    readonly extensions: string

    onclose: ((this: WebSocket, ev: WebSocketEventMap['close']) => any) | null
    onerror: ((this: WebSocket, ev: WebSocketEventMap['error']) => any) | null
    onmessage: ((this: WebSocket, ev: WebSocketEventMap['message']) => any) | null
    onopen: ((this: WebSocket, ev: WebSocketEventMap['open']) => any) | null

    readonly protocol: string
    readonly readyState: number
    readonly url: string

    close(code?: number, reason?: string): void
    send(data: string | ArrayBufferLike | Blob | ArrayBufferView): void

    readonly CLOSED: number
    readonly CLOSING: number
    readonly CONNECTING: number
    readonly OPEN: number

    addEventListener<K extends keyof WebSocketEventMap>(
      type: K,
      listener: (this: WebSocket, ev: WebSocketEventMap[K]) => any,
      options?: boolean | AddEventListenerOptions
    ): void
    addEventListener(
      type: string,
      listener: EventListenerOrEventListenerObject,
      options?: boolean | AddEventListenerOptions
    ): void
    removeEventListener<K extends keyof WebSocketEventMap>(
      type: K,
      listener: (this: WebSocket, ev: WebSocketEventMap[K]) => any,
      options?: boolean | EventListenerOptions
    ): void
    removeEventListener(
      type: string,
      listener: EventListenerOrEventListenerObject,
      options?: boolean | EventListenerOptions
    ): void
  }

  interface WebSocketConstructor {
    prototype: WebSocket
    new (url: string | URL, protocols?: string | string[] | WebSocketInit): WebSocket
    readonly CLOSED: number
    readonly CLOSING: number
    readonly CONNECTING: number
    readonly OPEN: number
  }

  interface CloseEventInit extends EventInit {
    code?: number
    reason?: string
    wasClean?: boolean
  }

  interface CloseEvent extends Event {
    readonly code: number
    readonly reason: string
    readonly wasClean: boolean
  }

  interface CloseEventConstructor {
    prototype: CloseEvent
    new (type: string, eventInitDict?: CloseEventInit): CloseEvent
  }

  interface MessageEventInit<T = any> extends EventInit {
    data?: T
    lastEventId?: string
    origin?: string
    ports?: MessagePort[]
    source?: MessagePort | null
  }

  interface MessageEvent<T = any> extends Event {
    readonly data: T
    readonly lastEventId: string
    readonly origin: string
    readonly ports: readonly MessagePort[]
    readonly source: MessagePort | null
    initMessageEvent(
      type: string,
      bubbles?: boolean,
      cancelable?: boolean,
      data?: any,
      origin?: string,
      lastEventId?: string,
      source?: MessagePort | null,
      ports?: MessagePort[]
    ): void;
  }

  interface MessageEventConstructor {
    prototype: MessageEvent
    new<T>(type: string, eventInitDict?: MessageEventInit<T>): MessageEvent<T>
  }

  interface ErrorEventInit extends EventInit {
    message?: string
    filename?: string
    lineno?: number
    colno?: number
    error?: any
  }

  interface ErrorEvent extends Event {
    readonly message: string
    readonly filename: string
    readonly lineno: number
    readonly colno: number
    readonly error: Error
  }

  interface ErrorEventConstructor {
    prototype: ErrorEvent
    new (type: string, eventInitDict?: ErrorEventInit): ErrorEvent
  }

  interface WebSocketInit {
    protocols?: string | string[],
    dispatcher?: object,
    headers?: HeadersInit
  }

  interface EventSourceEventMap {
    error: ErrorEvent
    message: MessageEvent
    open: Event
  }

  interface EventSource extends EventTarget {
    close(): void
    readonly CLOSED: 2
    readonly CONNECTING: 0
    readonly OPEN: 1
    onerror: ((this: EventSource, ev: ErrorEvent) => any) | null
    onmessage: ((this: EventSource, ev: MessageEvent) => any) | null
    onopen: ((this: EventSource, ev: Event) => any) | null
    readonly readyState: 0 | 1 | 2
    readonly url: string
    readonly withCredentials: boolean

    addEventListener<K extends keyof EventSourceEventMap>(
      type: K,
      listener: (this: EventSource, ev: EventSourceEventMap[K]) => any,
      options?: boolean | AddEventListenerOptions
    ): void
    addEventListener(
      type: string,
      listener: EventListenerOrEventListenerObject,
      options?: boolean | AddEventListenerOptions
    ): void
    removeEventListener<K extends keyof EventSourceEventMap>(
      type: K,
      listener: (this: EventSource, ev: EventSourceEventMap[K]) => any,
      options?: boolean | EventListenerOptions
    ): void
    removeEventListener(
      type: string,
      listener: EventListenerOrEventListenerObject,
      options?: boolean | EventListenerOptions
    ): void
  }

  interface EventSourceConstructor {
    prototype: EventSource
    new (url: string | URL, init?: EventSourceInit): EventSource
    readonly CLOSED: 2
    readonly CONNECTING: 0
    readonly OPEN: 1
  }

  interface EventSourceInit {
    withCredentials?: boolean
    // @deprecated use `node.dispatcher` instead
    dispatcher?: object
    node?: {
      dispatcher?: object
      reconnectionTime?: number
    }
  }
}
