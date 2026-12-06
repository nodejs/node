declare namespace InternalBlobBinding {
  interface BlobReader {
    pull(callback: (status: number, buffer?: ArrayBuffer) => void, sync?: boolean): number;
    setWakeup(callback?: () => void): void;
  }

  interface BlobHandle {
    getReader(): BlobReader;
    slice(start: number, end: number): BlobHandle;
  }
}

export interface BlobBinding {
  createBlob(sources: Array<Uint8Array | InternalBlobBinding.BlobHandle>, length: number): InternalBlobBinding.BlobHandle;
  getDataObject(id: string): [handle: InternalBlobBinding.BlobHandle | undefined, length: number, type: string] | undefined;
  storeDataObject(id: string, handle: InternalBlobBinding.BlobHandle, size: number, type: string): void;
}
