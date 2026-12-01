'use strict';

// Modeled very closely on the AbortController implementation
// in https://github.com/mysticatea/abort-controller (MIT license)

const {
  ArrayPrototypePush,
  FunctionPrototypeCall,
  ObjectAssign,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectPrototypeIsPrototypeOf,
  ObjectSetPrototypeOf,
  PromiseResolve,
  PromiseWithResolvers,
  SafeFinalizationRegistry,
  SafeSet,
  SafeWeakMap,
  SafeWeakRef,
  Symbol,
  SymbolToStringTag,
} = primordials;

const {
  defineEventHandler,
  EventTarget,
  Event,
  kEvents,
  kTrustEvent,
  kNewListener,
  kRemoveListener,
  kResistStopPropagation,
  kWeakHandler,
} = require('internal/event_target');
const { kMaxEventTargetListeners } = require('events');
const {
  customInspectSymbol,
  kEmptyObject,
  kEnumerableProperty,
} = require('internal/util');
const { inspect } = require('internal/util/inspect');
const {
  codes: {
    ERR_ILLEGAL_CONSTRUCTOR,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_THIS,
  },
  isErrorStackTraceLimitWritable,
} = require('internal/errors');
const {
  converters,
  createInterfaceConverter,
  createSequenceConverter,
} = require('internal/webidl');

const {
  validateObject,
  validateUint32,
  kValidateObjectAllowObjects,
} = require('internal/validators');

const {
  DOMException,
} = internalBinding('messaging');

const {
  clearTimeout,
  setTimeout,
} = require('timers');
const assert = require('internal/assert');

const {
  kDeserialize,
  kTransfer,
  kTransferList,
  markTransferMode,
} = require('internal/worker/js_transferable');

let _MessageChannel;

const kDontThrowSymbol = Symbol('kDontThrowSymbol');

const kTrustedEventInit = ObjectFreeze({ [kTrustEvent]: true });

// V8 doesn't optimize keyed super property access such as
// super[kNewListener](), so call the EventTarget implementations directly.
const {
  [kNewListener]: eventTargetNewListener,
  [kRemoveListener]: eventTargetRemoveListener,
} = EventTarget.prototype;

// Loading the MessageChannel and markTransferable have to be done lazily
// because otherwise we'll end up with a require cycle that ends up with
// an incomplete initialization of abort_controller.

function lazyMessageChannel() {
  _MessageChannel ??= require('internal/worker/io').MessageChannel;
  return new _MessageChannel();
}

const clearTimeoutRegistry = new SafeFinalizationRegistry((holder) => {
  if (holder.timeout !== undefined) {
    clearTimeout(holder.timeout);
  }
});

// Each followed composite signal is registered once. When it is collected,
// remove it from the dependant signals of its remaining sources.
const dependantSignalsCleanupRegistry = new SafeFinalizationRegistry(
  ({ sourceSignals, dependantSignalRef }) => {
    for (const sourceSignalRef of sourceSignals) {
      sourceSignalRef.deref()?.[kDependantSignals]?.delete(dependantSignalRef);
    }
  });

const gcPersistentSignals = new SafeSet();

// Each source signal is registered once, when it gets its first dependant.
// When it is collected, remove it from the source signals of its remaining
// dependants. Registering per source rather than per (source, dependant) pair
// avoids unregister tokens, which are expensive to register.
const sourceSignalsCleanupRegistry = new SafeFinalizationRegistry(({ sourceSignalRef, dependantSignals }) => {
  for (const composedSignalRef of dependantSignals) {
    const composedSignal = composedSignalRef.deref();
    if (composedSignal !== undefined) {
      composedSignal[kSourceSignals].delete(sourceSignalRef);

      if (!hasAbortableSources(composedSignal)) {
        // This signal will no longer abort. There's no need to keep it in the gcPersistentSignals set.
        gcPersistentSignals.delete(composedSignal);
      }
    }
  }
});

const kCloneData = Symbol('kCloneData');
const kTimeout = Symbol('kTimeout');
const kMakeTransferable = Symbol('kMakeTransferable');
const kComposite = Symbol('kComposite');
const kFollowing = Symbol('kFollowing');
const kWeakRef = Symbol('kWeakRef');
const kSourceSignals = Symbol('kSourceSignals');
// The timeout signals among the sources of a composite signal: undefined, or
// an array holding them strongly. A timeout signal is aborted by its timer,
// which only holds it weakly, so a composite signal holds its timeout sources
// for as long as it can be aborted by them.
const kTimeoutSources = Symbol('kTimeoutSources');
const kDependantSignals = Symbol('kDependantSignals');
// The sources of a composite signal that are not genuine AbortSignals (for
// example from a polyfill): undefined, or a SafeSet of the entries following
// them (see followForeignSignal()).
const kForeignSources = Symbol('kForeignSources');

// A signal's own WeakRef, shared by every composite that follows it so that
// a long-lived source doesn't allocate a new WeakRef per AbortSignal.any().
function getWeakRef(signal) {
  return signal[kWeakRef] ??= new SafeWeakRef(signal);
}

// Whether a composite signal has any source that can still abort it.
function hasAbortableSources(signal) {
  return signal[kSourceSignals]?.size > 0 ||
    signal[kForeignSources]?.size > 0;
}

// When a composite signal is collected first, stop following its foreign
// sources, so that a long-lived foreign signal doesn't accumulate listeners.
const compositeForeignSourcesRegistry = new SafeFinalizationRegistry(
  (entries) => releaseForeignSources(entries));

// Foreign source -> SafeSet of the entries following it. Like the
// kDependantSignals of genuine sources, this lets each foreign source be
// registered with foreignSourceRegistry once, rather than once per composite
// following it, which would accumulate registrations on a long-lived source.
const foreignSourceFollowers = new SafeWeakMap();

// When a foreign source is collected, forget it, so that the composite
// signals following it aren't retained for its sake.
const foreignSourceRegistry = new SafeFinalizationRegistry((followers) => {
  for (const entry of followers) {
    const composite = entry.compositeRef.deref();
    const entries = composite?.[kForeignSources];
    if (entries === undefined || !entries.delete(entry)) continue;
    if (!hasAbortableSources(composite)) {
      gcPersistentSignals.delete(composite);
    }
  }
});

// Makes the composite signal `composite` follow `source`, which is not a
// genuine AbortSignal, through its public 'abort' event. The listener only
// holds the composite weakly, like the following of genuine sources. The
// caller makes sure that a composite follows each source once.
function followForeignSignal(composite, source) {
  let entries = composite[kForeignSources];
  if (entries === undefined) {
    entries = composite[kForeignSources] = new SafeSet();
    compositeForeignSourcesRegistry.register(composite, entries);
  }
  const compositeRef = getWeakRef(composite);
  const sourceRef = new SafeWeakRef(source);
  const entry = {
    __proto__: null,
    compositeRef,
    sourceRef,
    // Holds neither the composite nor the source strongly, so that the
    // registries above can collect them.
    handler: () => {
      const signal = compositeRef.deref();
      if (signal !== undefined) {
        abortSignal(signal, getAbortReason(sourceRef.deref()));
      }
    },
    handle: undefined,
  };
  entries.add(entry);
  let followers = foreignSourceFollowers.get(source);
  if (followers === undefined) {
    followers = new SafeSet();
    foreignSourceFollowers.set(source, followers);
    foreignSourceRegistry.register(source, followers);
  }
  followers.add(entry);
  entry.handle = addAbortAlgorithm(source, entry.handler);
}

// Stops following the foreign sources of a composite signal.
function releaseForeignSources(entries) {
  for (const entry of entries) {
    entries.delete(entry);
    const source = entry.sourceRef.deref();
    if (source !== undefined) {
      foreignSourceFollowers.get(source)?.delete(entry);
      removeAbortAlgorithm(source, entry.handle);
    }
  }
}

function customInspect(self, obj, depth, options) {
  if (depth < 0)
    return self;

  const opts = ObjectAssign({}, options, {
    depth: options.depth === null ? null : options.depth - 1,
  });

  return `${self.constructor.name} ${inspect(obj, opts)}`;
}

// Accessors for the private #aborted and #reason fields of AbortSignal, for
// code outside the class body. They are assigned in the class's static
// initializer.
let isAbortSignal;
let isAborted;
let getAbortReason;
let abortSignal;
let runAbort;
let addAbortAlgorithm;
let removeAbortAlgorithm;
let runAbortAlgorithms;
let getAbortAlgorithmCount;
let throwIfAborted;

// A weakly held abort algorithm. The algorithm is kept alive by its retainer
// (through weakAbortAlgorithmRetainers) rather than by the signal, so that a
// long-lived signal doesn't keep the retainer alive.
class WeakAbortAlgorithm {
  constructor(algorithm, retainer) {
    this.ref = new SafeWeakRef(algorithm);
    this.retainerRef = new SafeWeakRef(retainer);
  }
}

// Retainer -> set of the weak abort algorithms it keeps alive.
const weakAbortAlgorithmRetainers = new SafeWeakMap();

// When a weak abort algorithm is collected, remove it from its signal.
const weakAbortAlgorithmRegistry = new SafeFinalizationRegistry(
  ({ signalRef, entry }) => {
    const signal = signalRef.deref();
    if (signal !== undefined) removeAbortAlgorithm(signal, entry);
  });

function emitUncaughtException(err) {
  process.nextTick(() => { throw err; });
}

let kAbortListenerOptions;

function validateThisAbortSignal(obj) {
  if (!isAbortSignal(obj))
    throw new ERR_INVALID_THIS('AbortSignal');
}

function followCompositeSignal(signal) {
  if (signal[kFollowing] || isAborted(signal) || !signal[kSourceSignals]?.size) {
    return;
  }

  const resultSignalWeakRef = getWeakRef(signal);
  const sourceSignals = signal[kSourceSignals];

  dependantSignalsCleanupRegistry.register(signal, {
    sourceSignals,
    dependantSignalRef: resultSignalWeakRef,
  });

  for (const sourceSignalWeakRef of sourceSignals) {
    const sourceSignal = sourceSignalWeakRef.deref();
    if (sourceSignal === undefined) {
      sourceSignals.delete(sourceSignalWeakRef);
      continue;
    }

    if (isAborted(sourceSignal)) {
      abortSignal(signal, getAbortReason(sourceSignal));
      return;
    }

    let dependantSignals = sourceSignal[kDependantSignals];
    if (dependantSignals === undefined) {
      dependantSignals = sourceSignal[kDependantSignals] = new SafeSet();
      sourceSignalsCleanupRegistry.register(sourceSignal, {
        sourceSignalRef: sourceSignalWeakRef,
        dependantSignals,
      });
    }
    dependantSignals.add(resultSignalWeakRef);
  }

  signal[kFollowing] = true;
}

// Because the AbortSignal timeout cannot be canceled, we don't want the
// presence of the timer alone to keep the AbortSignal from being garbage
// collected if it otherwise no longer accessible. We also don't want the
// timer to keep the Node.js process open on it's own. Therefore, we wrap
// the AbortSignal in a WeakRef and have the setTimeout callback close
// over the WeakRef rather than directly over the AbortSignal, and we unref
// the created timer object. Separately, we add the signal to a
// FinalizerRegistry that will clear the timeout when the signal is gc'd.
// The registry holds the timeout through a holder that is emptied once the
// timer fires, which releases the fired timer without having to unregister
// the signal. Registering with an unregister token is several times more
// expensive than registering without one.
function setWeakAbortSignalTimeout(weakRef, delay) {
  const holder = { timeout: undefined };
  holder.timeout = setTimeout(() => {
    holder.timeout = undefined;
    const signal = weakRef.deref();
    if (signal !== undefined) {
      gcPersistentSignals.delete(signal);
      abortSignal(
        signal,
        new DOMException(
          'The operation was aborted due to timeout',
          'TimeoutError'));
    }
  }, delay);
  holder.timeout.unref();
  return holder;
}

// The default reason captures no stack. A captured stack keeps the receivers
// and functions of the aborting caller's frames alive until it is formatted,
// so a retained signal would keep the aborted work alive, and formatting it
// eagerly costs several microseconds per abort. Callers that want the stack
// can pass their own reason.
// Refs: https://github.com/nodejs/node/issues/66192
function createDefaultAbortReason() {
  if (!isErrorStackTraceLimitWritable()) {
    return new DOMException('This operation was aborted', 'AbortError');
  }
  const limit = Error.stackTraceLimit;
  Error.stackTraceLimit = 0;
  const reason = new DOMException('This operation was aborted', 'AbortError');
  Error.stackTraceLimit = limit;
  return reason;
}

class AbortSignal extends EventTarget {
  #aborted;
  #reason;
  // https://dom.spec.whatwg.org/#abortsignal-abort-algorithms
  // undefined, or a SafeSet of algorithms (functions) and WeakAbortAlgorithms.
  #abortAlgorithms;
  #strongAbortAlgorithms;

  static {
    isAbortSignal = (value) => {
      return typeof value === 'object' && value !== null && #aborted in value;
    };

    /**
     * Returns whether `signal` is aborted. Internal code should use this
     * rather than reading `signal.aborted`, which user code can replace (on
     * the instance or on AbortSignal.prototype) to run arbitrary code or to
     * misreport the state. For a genuine AbortSignal this reads the private
     * state. Other objects accepted as signals (validateAbortSignal() only
     * requires an `aborted` property) fall back to the public property.
     * `undefined` and `null` are treated as not aborted.
     * @param {AbortSignal | { aborted: boolean } | undefined | null} signal
     * @returns {boolean}
     */
    isAborted = (signal) => {
      if (signal == null) return false;
      if (typeof signal === 'object' && #aborted in signal) {
        return signal.#aborted;
      }
      return !!signal.aborted;
    };

    /**
     * Returns the abort reason of `signal`. Like isAborted(), this reads the
     * private state of a genuine AbortSignal and falls back to the public
     * `reason` property for other objects.
     * @param {AbortSignal | { reason: any } | undefined | null} signal
     * @returns {any}
     */
    getAbortReason = (signal) => {
      if (signal == null) return undefined;
      if (typeof signal === 'object' && #reason in signal) {
        return signal.#reason;
      }
      return signal.reason;
    };

    /**
     * Throws the abort reason of `signal` if it is aborted, like
     * signal.throwIfAborted() but without calling the public (and
     * user-replaceable) method of a genuine AbortSignal.
     * @param {AbortSignal | object | undefined | null} signal
     */
    throwIfAborted = (signal) => {
      if (signal == null) return;
      if (typeof signal === 'object' && #aborted in signal) {
        if (signal.#aborted) throw signal.#reason;
        return;
      }
      // Like the steps of throwIfAborted(), so that AbortSignal-like objects
      // that don't implement the method are supported.
      if (signal.aborted) throw signal.reason;
    };


    /**
     * Adds an abort algorithm to `signal`: an internal reaction to the signal
     * aborting that is run before the 'abort' event is dispatched, and that
     * user code can neither observe nor prevent (for example with
     * stopImmediatePropagation()). Internal code should use this rather than
     * signal.addEventListener('abort', ...).
     * Refs: https://dom.spec.whatwg.org/#abortsignal-add
     *
     * If `weakRetainer` is given, `signal` holds `algorithm` weakly, and it
     * stays registered for as long as `weakRetainer` is alive.
     *
     * For objects that only look like an AbortSignal, this falls back to
     * adding a once 'abort' listener through the public API.
     * @param {AbortSignal | object} signal
     * @param {Function} algorithm Called with no arguments.
     * @param {object} [weakRetainer]
     * @returns {any} A handle to pass to removeAbortAlgorithm(), or
     *   undefined if `signal` is already aborted.
     */
    addAbortAlgorithm = (signal, algorithm, weakRetainer) => {
      if (signal == null) return undefined;
      if (typeof signal !== 'object' || signal === null ||
          !(#aborted in signal)) {
        const options = weakRetainer === undefined ?
          kAbortListenerOptions ??= ObjectFreeze({
            __proto__: null, once: true, [kResistStopPropagation]: true,
          }) :
          {
            __proto__: null,
            once: true,
            [kResistStopPropagation]: true,
            [kWeakHandler]: weakRetainer,
          };
        signal.addEventListener('abort', algorithm, options);
        return algorithm;
      }

      // 1. If signal is aborted, then return.
      if (signal.#aborted) return undefined;

      // 2. Append algorithm to signal's abort algorithms.
      let algorithms = signal.#abortAlgorithms;
      if (algorithms === undefined) {
        algorithms = signal.#abortAlgorithms = new SafeSet();
      }

      let entry = algorithm;
      if (weakRetainer !== undefined) {
        entry = new WeakAbortAlgorithm(algorithm, weakRetainer);
        let retained = weakAbortAlgorithmRetainers.get(weakRetainer);
        if (retained === undefined) {
          retained = new SafeSet();
          weakAbortAlgorithmRetainers.set(weakRetainer, retained);
        }
        retained.add(algorithm);
        weakAbortAlgorithmRegistry.register(algorithm, {
          __proto__: null,
          signalRef: getWeakRef(signal),
          entry,
        });
        algorithms.add(entry);
        // Weakly held algorithms don't keep the signal alive, but they do
        // need composite signals to follow their sources.
        if (signal[kComposite]) followCompositeSignal(signal);
        return entry;
      }

      if (algorithms.has(entry)) return entry;
      algorithms.add(entry);
      if (++signal.#strongAbortAlgorithms === 1) {
        if (signal[kComposite]) followCompositeSignal(signal);
        if (signal[kTimeout] || (signal[kComposite] && hasAbortableSources(signal))) {
          // Like a strong 'abort' listener, a strong abort algorithm keeps a
          // timeout or non-empty composite signal alive until it aborts.
          gcPersistentSignals.add(signal);
        }
      }
      return entry;
    };

    /**
     * Removes an abort algorithm added with addAbortAlgorithm().
     * Refs: https://dom.spec.whatwg.org/#abortsignal-remove
     * @param {AbortSignal | object} signal
     * @param {any} handle The value addAbortAlgorithm() returned.
     */
    removeAbortAlgorithm = (signal, handle) => {
      if (signal == null || handle === undefined) return;
      if (typeof signal !== 'object' || signal === null ||
          !(#aborted in signal)) {
        signal.removeEventListener('abort', handle);
        return;
      }
      const algorithms = signal.#abortAlgorithms;
      if (algorithms === undefined || !algorithms.delete(handle)) return;
      if (handle instanceof WeakAbortAlgorithm) {
        // Stop the retainer from keeping the algorithm alive.
        const algorithm = handle.ref.deref();
        const retainer = handle.retainerRef.deref();
        if (algorithm !== undefined && retainer !== undefined) {
          weakAbortAlgorithmRetainers.get(retainer)?.delete(algorithm);
        }
        return;
      }
      if (--signal.#strongAbortAlgorithms === 0 &&
          signal[kEvents]?.get('abort') === undefined) {
        gcPersistentSignals.delete(signal);
      }
    };

    // For tests: the number of abort algorithms registered on `signal`.
    getAbortAlgorithmCount = (signal) => signal.#abortAlgorithms?.size ?? 0;

    // https://dom.spec.whatwg.org/#run-the-abort-steps steps 1 and 2.
    runAbortAlgorithms = (signal, algorithms) => {
      // Iterate the live set, so that an algorithm removed by an earlier one
      // doesn't run. Algorithms can't be added, as the signal is aborted.
      for (const entry of algorithms) {
        let algorithm = entry;
        if (typeof entry !== 'function') {
          algorithm = entry.ref.deref();
          if (algorithm === undefined) continue;
          weakAbortAlgorithmRetainers.get(entry.retainerRef.deref())?.delete(algorithm);
        }
        try {
          algorithm();
        } catch (err) {
          emitUncaughtException(err);
        }
      }
      signal.#abortAlgorithms = undefined;
      signal.#strongAbortAlgorithms = 0;
    };

    // https://dom.spec.whatwg.org/#dom-abortsignal-abort
    abortSignal = (signal, reason) => {
      // 1. If signal is aborted, then return.
      if (signal.#aborted) return;

      // 2. Set signal's abort reason to reason if it is given;
      //    otherwise to a new "AbortError" DOMException.
      signal.#aborted = true;
      signal.#reason = reason;

      // 3. Let dependentSignalsToAbort be a new list.
      // The list is only allocated when there are dependent signals.
      let dependentSignalsToAbort;

      // 4. For each dependentSignal of signal's dependent signals:
      const dependantSignals = signal[kDependantSignals];
      if (dependantSignals !== undefined && dependantSignals.size > 0) {
        dependentSignalsToAbort = ObjectSetPrototypeOf([], null);
        dependantSignals.forEach((s) => {
          const dependentSignal = s.deref();
          // 1. If dependentSignal is not aborted, then:
          if (dependentSignal && !dependentSignal.#aborted) {
            // 1. Set dependentSignal's abort reason to signal's abort reason.
            dependentSignal.#reason = reason;
            dependentSignal.#aborted = true;
            // 2. Append dependentSignal to dependentSignalsToAbort.
            dependentSignalsToAbort[dependentSignalsToAbort.length] = dependentSignal;
          }
        });
      }

      // 5. Run the abort steps for signal
      runAbort(signal);

      // 6. For each dependentSignal of dependentSignalsToAbort,
      //    run the abort steps for dependentSignal.
      if (dependentSignalsToAbort !== undefined) {
        for (let i = 0; i < dependentSignalsToAbort.length; i++) {
          const dependentSignal = dependentSignalsToAbort[i];
          runAbort(dependentSignal);
          // A transitively-aborted dependent signal can never abort again, so there
          // is no longer any reason to keep it alive. Dropping it from
          // gcPersistentSignals lets it be collected, which in turn prunes its
          // WeakRef from its sources' kDependantSignals sets. Otherwise, an observed
          // composite that follows a long-lived source stays retained forever and
          // its entry accumulates in that source's kDependantSignals.
          gcPersistentSignals.delete(dependentSignal);
        }
      }

      // Clean up the signal from gcPersistentSignals. Its sources are left
      // alone: whatever keeps them alive is unrelated to this signal.
      gcPersistentSignals.delete(signal);
    };

    // To run the abort steps for an AbortSignal signal
    runAbort = (signal) => {
      // An aborted composite signal no longer needs to follow its sources.
      if (signal[kComposite]) {
        signal[kTimeoutSources] = undefined;
        if (signal[kForeignSources] !== undefined) {
          releaseForeignSources(signal[kForeignSources]);
        }
      }

      // 1. For each algorithm of signal's abort algorithms: run algorithm.
      // 2. Empty signal's abort algorithms.
      const algorithms = signal.#abortAlgorithms;
      if (algorithms !== undefined) {
        runAbortAlgorithms(signal, algorithms);
      }

      // 3. Fire an event named abort at signal.
      // Firing an event at a signal without abort listeners has no observable
      // effect, so skip allocating and dispatching it.
      const root = signal[kEvents]?.get('abort');
      if (root === undefined || root.next === undefined) {
        return;
      }
      const event = new Event('abort', kTrustedEventInit);
      signal.dispatchEvent(event);
    };

    converters.AbortSignal = createInterfaceConverter(
      'AbortSignal', isAbortSignal);
  }

  /**
   * Takes positional arguments rather than an options object: destructuring
   * the default kEmptyObject, which V8 keeps in dictionary mode, cost more
   * than the rest of the constructor.
   * @param {symbol | undefined} dontThrowSymbol
   * @param {boolean} [aborted]
   * @param {any} [reason]
   * @param {boolean} [transferable]
   * @param {boolean} [composite]
   * @private
   */
  constructor(dontThrowSymbol = undefined, aborted = false, reason = undefined,
              transferable = false, composite = false) {
    if (dontThrowSymbol !== kDontThrowSymbol) {
      throw new ERR_ILLEGAL_CONSTRUCTOR();
    }
    super();

    this[kMaxEventTargetListeners] = 0;
    this.#aborted = aborted;
    this.#reason = reason;
    this.#abortAlgorithms = undefined;
    this.#strongAbortAlgorithms = 0;
    this[kComposite] = composite;
    // Signals that become sources of AbortSignal.any() get these slots later.
    // Initialize them up front so that adding them doesn't change the shape
    // of live signals and make the call sites that use them polymorphic.
    this[kWeakRef] = undefined;
    this[kDependantSignals] = undefined;
    if (composite) {
      this[kTimeout] = false;
      this[kFollowing] = false;
      this[kSourceSignals] = undefined;
      this[kForeignSources] = undefined;
      this[kTimeoutSources] = undefined;
    }
    if (transferable) {
      markTransferMode(this, false, true);
    }
  }

  /**
   * @type {boolean}
   */
  get aborted() {
    validateThisAbortSignal(this);
    return this.#aborted;
  }

  /**
   * @type {any}
   */
  get reason() {
    validateThisAbortSignal(this);
    return this.#reason;
  }

  throwIfAborted() {
    validateThisAbortSignal(this);
    if (this.#aborted) {
      throw this.#reason;
    }
  }

  [customInspectSymbol](depth, options) {
    return customInspect(this, {
      aborted: this.aborted,
    }, depth, options);
  }

  /**
   * @param {any} [reason]
   * @returns {AbortSignal}
   */
  static abort(reason = createDefaultAbortReason()) {
    return new AbortSignal(kDontThrowSymbol, true, reason);
  }

  /**
   * @param {number} delay
   * @returns {AbortSignal}
   */
  static timeout(delay) {
    validateUint32(delay, 'delay', false);
    const signal = new AbortSignal(kDontThrowSymbol);
    signal[kTimeout] = true;
    clearTimeoutRegistry.register(
      signal,
      setWeakAbortSignalTimeout(getWeakRef(signal), delay));
    return signal;
  }

  /**
   * @param {AbortSignal[]} signals
   * @returns {AbortSignal}
   */
  static any(signals) {
    const signalsArray = converters['sequence<AbortSignal or AbortSignal-like>'](
      signals,
      { __proto__: kEmptyObject, context: 'signals' },
    );

    const resultSignal = new AbortSignal(kDontThrowSymbol, false, undefined, false, true);
    if (!signalsArray.length) {
      return resultSignal;
    }

    resultSignal[kSourceSignals] = new SafeSet();

    // The timeout signals among the sources.
    let timeoutSources;
    // The foreign sources followed so far, to follow each one once.
    let foreignSources;

    for (let i = 0; i < signalsArray.length; i++) {
      const signal = signalsArray[i];

      // A signal that is not a genuine AbortSignal, e.g. from a polyfill, is
      // followed through its public API.
      if (!(#aborted in signal)) {
        if (signal.aborted) {
          abortSignal(resultSignal, signal.reason);
          return resultSignal;
        }
        foreignSources ??= new SafeSet();
        if (!foreignSources.has(signal)) {
          foreignSources.add(signal);
          followForeignSignal(resultSignal, signal);
        }
        continue;
      }

      if (signal.#aborted) {
        abortSignal(resultSignal, signal.#reason);
        return resultSignal;
      }

      if (!signal[kComposite]) {
        const signalWeakRef = getWeakRef(signal);
        if (resultSignal[kSourceSignals].has(signalWeakRef)) {
          continue;
        }
        resultSignal[kSourceSignals].add(signalWeakRef);
        if (signal[kTimeout]) {
          timeoutSources ??= [];
          ArrayPrototypePush(timeoutSources, signal);
        }
      } else if (!signal[kSourceSignals]) {
        continue;
      } else {
        for (const sourceSignalWeakRef of signal[kSourceSignals]) {
          const sourceSignal = sourceSignalWeakRef.deref();
          if (!sourceSignal) {
            continue;
          }
          assert(!sourceSignal[kComposite]);

          if (sourceSignal.#aborted) {
            abortSignal(resultSignal, sourceSignal.#reason);
            return resultSignal;
          }

          if (resultSignal[kSourceSignals].has(sourceSignalWeakRef)) {
            continue;
          }
          resultSignal[kSourceSignals].add(sourceSignalWeakRef);
          if (sourceSignal[kTimeout]) {
            timeoutSources ??= [];
            ArrayPrototypePush(timeoutSources, sourceSignal);
          }
        }
        // Also follow the foreign sources of the composite signal.
        const foreignEntries = signal[kForeignSources];
        if (foreignEntries !== undefined) {
          for (const entry of foreignEntries) {
            const source = entry.sourceRef.deref();
            if (source === undefined) continue;
            foreignSources ??= new SafeSet();
            if (!foreignSources.has(source)) {
              foreignSources.add(source);
              followForeignSignal(resultSignal, source);
            }
          }
        }
      }
    }

    if (timeoutSources !== undefined) {
      resultSignal[kTimeout] = true;
      resultSignal[kTimeoutSources] = timeoutSources;
    }

    // Preserve abort state even if sources are collected before this signal is
    // observed. Following uses weak references so unused signals can be collected.
    // Since aborting a source synchronously aborts the composites that follow it,
    // a composite's own abort state is always current and reading it doesn't
    // need to check its sources.
    followCompositeSignal(resultSignal);

    return resultSignal;
  }

  [kNewListener](size, type, listener, once, capture, passive, weak) {
    FunctionPrototypeCall(eventTargetNewListener, this, size, type, listener, once, capture, passive, weak);

    if (this[kComposite] && type === 'abort' && !this.#aborted && size === 1) {
      followCompositeSignal(this);
    }

    const isTimeoutOrNonEmptyCompositeSignal = this[kTimeout] || (this[kComposite] && hasAbortableSources(this));
    if (isTimeoutOrNonEmptyCompositeSignal &&
        type === 'abort' &&
        !this.#aborted &&
        !weak &&
        size === 1) {
      // If this is a timeout signal, or a non-empty composite signal, and we're adding a non-weak abort
      // listener, then we don't want it to be gc'd while the listener
      // is attached and the timer still hasn't fired. So, we retain a
      // strong ref that is held for as long as the listener is registered.
      gcPersistentSignals.add(this);
    }
  }

  [kRemoveListener](size, type, listener, capture) {
    FunctionPrototypeCall(eventTargetRemoveListener, this, size, type, listener, capture);
    const isTimeoutOrNonEmptyCompositeSignal = this[kTimeout] || (this[kComposite] && hasAbortableSources(this));
    // Composite signals that depend on a timeout signal hold it themselves
    // (see kTimeoutSources), so this doesn't need to keep it alive for them.
    if (isTimeoutOrNonEmptyCompositeSignal &&
        type === 'abort' &&
        size === 0 &&
        this.#strongAbortAlgorithms === 0) {
      gcPersistentSignals.delete(this);
    }
  }

  [kTransfer]() {
    validateThisAbortSignal(this);
    const aborted = this.#aborted;
    if (aborted) {
      const reason = this.#reason;
      return {
        data: { __proto__: kEmptyObject, aborted, reason },
        deserializeInfo: 'internal/abort_controller:ClonedAbortSignal',
      };
    }

    const { port1, port2 } = this[kCloneData];
    this[kCloneData] = undefined;

    addAbortAlgorithm(this, () => {
      port1.postMessage(this.#reason);
      port1.close();
    });

    return {
      data: { __proto__: kEmptyObject, port: port2 },
      deserializeInfo: 'internal/abort_controller:ClonedAbortSignal',
    };
  }

  [kTransferList]() {
    if (!this.#aborted) {
      const { port1, port2 } = lazyMessageChannel();
      port1.unref();
      port2.unref();
      this[kCloneData] = {
        port1,
        port2,
      };
      return [port2];
    }
    return [];
  }

  [kDeserialize]({ aborted, reason, port }) {
    if (aborted) {
      this.#aborted = true;
      this.#reason = reason;
      return;
    }

    port.onmessage = ({ data }) => {
      abortSignal(this, data);
      port.close();
      port.onmessage = undefined;
    };
    // The receiving port, by itself, should never keep the event loop open.
    // The unref() has to be called *after* setting the onmessage handler.
    port.unref();
  }
}

converters['sequence<AbortSignal>'] = createSequenceConverter(converters.AbortSignal);
// Whether `value` can be followed by AbortSignal.any() or util.aborted() even
// though it is not a genuine AbortSignal: an object with an `aborted` property
// and the 'abort' event listener methods, like an AbortSignal polyfill. Objects
// that inherit from AbortSignal.prototype without being AbortSignals, including
// Proxies of AbortSignals, are not: they are forgeries of genuine AbortSignals,
// and their inherited members throw.
function isAbortSignalLike(value) {
  return typeof value === 'object' && value !== null && 'aborted' in value &&
    !ObjectPrototypeIsPrototypeOf(AbortSignal.prototype, value) &&
    typeof value.addEventListener === 'function' &&
    typeof value.removeEventListener === 'function';
}

// AbortSignal.any() and util.aborted() also accept AbortSignal-like objects,
// like AbortSignal polyfills, which they follow through their public API.
converters['AbortSignal or AbortSignal-like'] = createInterfaceConverter(
  'AbortSignal',
  (value) => isAbortSignal(value) || isAbortSignalLike(value));
converters['sequence<AbortSignal or AbortSignal-like>'] = createSequenceConverter(
  converters['AbortSignal or AbortSignal-like']);

function ClonedAbortSignal() {
  return new AbortSignal(kDontThrowSymbol, false, undefined, true);
}
ClonedAbortSignal.prototype[kDeserialize] = () => {};

ObjectDefineProperties(AbortSignal.prototype, {
  aborted: kEnumerableProperty,
});

ObjectDefineProperty(AbortSignal.prototype, SymbolToStringTag, {
  __proto__: null,
  writable: false,
  enumerable: false,
  configurable: true,
  value: 'AbortSignal',
});

defineEventHandler(AbortSignal.prototype, 'abort');

// Accessors for AbortController's private state, assigned in its static
// initializer. Internal code should use these rather than the public (and
// user-replaceable) `signal` getter and abort() method.
let getControllerSignal;
let signalAbort;

class AbortController {
  #signal;

  static {
    /**
     * Returns the signal of `controller`.
     * Refs: https://dom.spec.whatwg.org/#abortcontroller-signal
     * @param {AbortController} controller
     * @returns {AbortSignal}
     */
    getControllerSignal = (controller) => {
      return controller.#signal ??= new AbortSignal(kDontThrowSymbol);
    };

    /**
     * Signals abort on `controller`.
     * Refs: https://dom.spec.whatwg.org/#abortcontroller-signal-abort
     * @param {AbortController} controller
     * @param {any} [reason]
     */
    signalAbort = (controller, reason = createDefaultAbortReason()) => {
      abortSignal(controller.#signal ??= new AbortSignal(kDontThrowSymbol), reason);
    };
  }

  /**
   * @type {AbortSignal}
   */
  get signal() {
    this.#signal ??= new AbortSignal(kDontThrowSymbol);

    return this.#signal;
  }

  /**
   * @param {any} [reason]
   */
  abort(reason = createDefaultAbortReason()) {
    abortSignal(this.#signal ??= new AbortSignal(kDontThrowSymbol), reason);
  }

  [customInspectSymbol](depth, options) {
    return customInspect(this, {
      signal: getControllerSignal(this),
    }, depth, options);
  }

  static [kMakeTransferable]() {
    const controller = new AbortController();
    controller.#signal = new AbortSignal(kDontThrowSymbol, false, undefined, true);
    return controller;
  }
}

/**
 * Enables the AbortSignal to be transferable using structuredClone/postMessage.
 * @param {AbortSignal} signal
 * @returns {AbortSignal}
 */
function transferableAbortSignal(signal) {
  if (!isAbortSignal(signal))
    throw new ERR_INVALID_ARG_TYPE('signal', 'AbortSignal', signal);
  markTransferMode(signal, false, true);
  return signal;
}

/**
 * Creates an AbortController with a transferable AbortSignal
 * @returns {AbortController}
 */
function transferableAbortController() {
  return AbortController[kMakeTransferable]();
}

/**
 * @param {AbortSignal} signal
 * @param {any} resource
 * @returns {Promise<void>}
 */
async function aborted(signal, resource) {
  converters['AbortSignal or AbortSignal-like'](
    signal, { __proto__: kEmptyObject, context: 'signal' });
  validateObject(resource, 'resource', kValidateObjectAllowObjects);
  if (isAborted(signal))
    return PromiseResolve();
  const abortPromise = PromiseWithResolvers();
  if (isAbortSignal(signal)) {
    addAbortAlgorithm(signal, abortPromise.resolve, resource);
  } else {
    // An AbortSignal-like object calls the algorithm as an 'abort' listener,
    // with the event as its argument. Drop it so the promise always resolves
    // with undefined.
    const handle = addAbortAlgorithm(signal, () => abortPromise.resolve(),
                                     resource);
    // An AbortSignal-like object can't hold the listener weakly, so remove it
    // once `resource` is collected instead.
    abortedResourceRegistry.register(resource, {
      __proto__: null,
      signalRef: new SafeWeakRef(signal),
      handle,
    });
  }
  return abortPromise.promise;
}

// Removes the 'abort' listener that aborted() added to an AbortSignal-like
// object once the resource it was tied to is collected.
const abortedResourceRegistry = new SafeFinalizationRegistry(
  ({ signalRef, handle }) => {
    const signal = signalRef.deref();
    if (signal !== undefined) removeAbortAlgorithm(signal, handle);
  });

ObjectDefineProperties(AbortController.prototype, {
  signal: kEnumerableProperty,
  abort: kEnumerableProperty,
});

ObjectDefineProperty(AbortController.prototype, SymbolToStringTag, {
  __proto__: null,
  writable: false,
  enumerable: false,
  configurable: true,
  value: 'AbortController',
});

module.exports = {
  AbortController,
  AbortSignal,
  ClonedAbortSignal,
  abortSignal,
  addAbortAlgorithm,
  aborted,
  getAbortAlgorithmCount,
  getAbortReason,
  getControllerSignal,
  isAbortSignal,
  isAborted,
  removeAbortAlgorithm,
  signalAbort,
  throwIfAborted,
  transferableAbortSignal,
  transferableAbortController,
};
