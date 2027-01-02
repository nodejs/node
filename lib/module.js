'use strict';

const {
  ArrayPrototypeSlice,
  ObjectDefineProperty,
  ObjectFreeze,
} = primordials;
const { getOptionValue } = require('internal/options');
const { setOwnProperty } = require('internal/util');
const {
  findSourceMap,
  getSourceMapsSupport,
  setSourceMapsSupport,
} = require('internal/source_map/source_map_cache');
const { Module } = require('internal/modules/cjs/loader');
const {
  SourceMap,
} = require('internal/source_map/source_map');
const {
  constants,
  enableCompileCache,
  flushCompileCache,
  getCompileCacheDir,
} = require('internal/modules/helpers');
const {
  findPackageJSON,
} = require('internal/modules/package_json_reader');
const { stripTypeScriptTypes } = require('internal/modules/typescript');
const { clearCache } = require('internal/modules/clear');

Module.constants = constants;
ObjectDefineProperty(Module, 'customConditions', {
  __proto__: null,
  get() {
    const value = ObjectFreeze(ArrayPrototypeSlice(getOptionValue('--conditions')));
    return setOwnProperty(this, 'customConditions', value);
  },
  enumerable: true,
  configurable: true,
});
Module.enableCompileCache = enableCompileCache;
Module.findPackageJSON = findPackageJSON;
Module.flushCompileCache = flushCompileCache;
Module.getCompileCacheDir = getCompileCacheDir;
Module.stripTypeScriptTypes = stripTypeScriptTypes;
Module.clearCache = clearCache;

// SourceMap APIs
Module.findSourceMap = findSourceMap;
Module.SourceMap = SourceMap;
Module.getSourceMapsSupport = getSourceMapsSupport;
Module.setSourceMapsSupport = setSourceMapsSupport;

module.exports = Module;
