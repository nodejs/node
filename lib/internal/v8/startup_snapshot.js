'use strict';

const {
  validateFunction,
} = require('internal/validators');
const {
  codes: {
    ERR_DUPLICATE_STARTUP_SNAPSHOT_MAIN_FUNCTION,
    ERR_NOT_BUILDING_SNAPSHOT,
    ERR_NOT_SUPPORTED_IN_SNAPSHOT,
  },
} = require('internal/errors');

const {
  setSerializeCallback,
  setDeserializeCallback,
  setDeserializeMainFunction: _setDeserializeMainFunction,
  isBuildingSnapshotBuffer,
} = internalBinding('mksnapshot');

function isBuildingSnapshot() {
  return isBuildingSnapshotBuffer[0];
}

function throwIfNotBuildingSnapshot() {
  if (!isBuildingSnapshot()) {
    throw new ERR_NOT_BUILDING_SNAPSHOT();
  }
}

function throwIfBuildingSnapshot(reason) {
  if (isBuildingSnapshot()) {
    throw new ERR_NOT_SUPPORTED_IN_SNAPSHOT(reason);
  }
}

const deserializeCallbacks = [];
const beforeUserDeserializeCallbacks = [];
let deserializeCallbackIsSet = false;
function runDeserializeCallbacks() {
  for (let i = 0; i < beforeUserDeserializeCallbacks.length; i++) {
    const { 0: callback, 1: data } = beforeUserDeserializeCallbacks[i];
    callback(data);
  }
  beforeUserDeserializeCallbacks.length = 0;
  for (let i = 0; i < deserializeCallbacks.length; i++) {
    const { 0: callback, 1: data } = deserializeCallbacks[i];
    callback(data);
  }
  deserializeCallbacks.length = 0;
}

function addDeserializeCallback(callback, data) {
  addDeserializeCallbackImpl(deserializeCallbacks, callback, data);
}

function addBeforeUserDeserializeCallback(callback, data) {
  addDeserializeCallbackImpl(beforeUserDeserializeCallbacks, callback, data);
}

function addDeserializeCallbackImpl(callbacks, callback, data) {
  throwIfNotBuildingSnapshot();
  validateFunction(callback, 'callback');
  if (!deserializeCallbackIsSet) {
    // TODO(joyeecheung): when the main function handling is done in JS,
    // the deserialize callbacks can always be invoked. For now only
    // store it in C++ when it's actually used to avoid unnecessary
    // C++ -> JS costs.
    setDeserializeCallback(runDeserializeCallbacks);
    deserializeCallbackIsSet = true;
  }
  callbacks[callbacks.length] = [callback, data];
}

const serializeCallbacks = [];
const afterUserSerializeCallbacks = [];  // Callbacks to run after user callbacks
function runSerializeCallbacks() {
  for (let i = 0; i < serializeCallbacks.length; i++) {
    const { 0: callback, 1: data } = serializeCallbacks[i];
    callback(data);
  }
  serializeCallbacks.length = 0;
  for (let i = 0; i < afterUserSerializeCallbacks.length; i++) {
    const { 0: callback, 1: data } = afterUserSerializeCallbacks[i];
    callback(data);
  }
  afterUserSerializeCallbacks.length = 0;
}

function addSerializeCallback(callback, data) {
  throwIfNotBuildingSnapshot();
  validateFunction(callback, 'callback');
  serializeCallbacks[serializeCallbacks.length] = [callback, data];
}

function addAfterUserSerializeCallback(callback, data) {
  afterUserSerializeCallbacks[afterUserSerializeCallbacks.length] = [callback, data];
}

function initializeCallbacks() {
  // Only run the serialize callbacks in snapshot building mode, otherwise
  // they throw.
  if (isBuildingSnapshot()) {
    setSerializeCallback(runSerializeCallbacks);
  }
}

let deserializeMainIsSet = false;
function setDeserializeMainFunction(callback, data) {
  throwIfNotBuildingSnapshot();
  // TODO(joyeecheung): In lib/internal/bootstrap/node.js, create a default
  // main function to run the lib/internal/main scripts and make sure that
  // the main function set in the snapshot building process takes precedence.
  validateFunction(callback, 'callback');
  if (deserializeMainIsSet) {
    throw new ERR_DUPLICATE_STARTUP_SNAPSHOT_MAIN_FUNCTION();
  }
  deserializeMainIsSet = true;

  _setDeserializeMainFunction(function deserializeMain() {
    const {
      prepareMainThreadExecution,
      markBootstrapComplete,
    } = require('internal/process/pre_execution');

    prepareMainThreadExecution(false);
    // Like SEA (FixupArgsForSEA), insert argv[0] at argv[1] so that user
    // args begin at argv[2], consistent with run_main_module.js.
    process.argv.splice(1, 0, process.argv[0]);
    markBootstrapComplete();
    callback(data);
  });
}

initializeCallbacks();
module.exports = {
  runDeserializeCallbacks,
  throwIfBuildingSnapshot,
  // Exposed to require('v8').startupSnapshot
  namespace: {
    addDeserializeCallback,
    addSerializeCallback,
    setDeserializeMainFunction,
    isBuildingSnapshot,
  },
  addAfterUserSerializeCallback,
  addBeforeUserDeserializeCallback,
};
