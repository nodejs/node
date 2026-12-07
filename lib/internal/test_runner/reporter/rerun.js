'use strict';

const {
  ArrayPrototypeEvery,
  ArrayPrototypeFilter,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  JSONStringify,
  MathMax,
} = primordials;
const { writeFileSync } = require('fs');
const { getRerunTestId } = require('internal/test_runner/utils');

// When a test's record is saved. A repeated test is saved once, from its first
// run, after every run passed. A test inherits the highest mode of its parents.
const kSaveNow = 0;
const kSaveLater = 1;
const kDontSave = 2;

function reportReruns(previousRuns, globalOptions) {
  return async function reporter(source) {
    const obj = { __proto__: null };
    const disambiguator = { __proto__: null };
    let currentSuite = null;
    const roots = [];

    function getTestId(data) {
      return getRerunTestId(globalOptions.cwd, data, data.entryFile);
    }

    function getIdentifier(data) {
      const baseIdentifier = getTestId(data);
      let identifier = baseIdentifier;
      if (disambiguator[baseIdentifier] !== undefined) {
        identifier += `:(${disambiguator[baseIdentifier]})`;
        disambiguator[baseIdentifier] += 1;
      } else {
        disambiguator[baseIdentifier] = 1;
      }
      return identifier;
    }

    function startTest(data) {
      const originalSuite = currentSuite;
      let saveMode = originalSuite?.saveMode ?? kSaveNow;
      if (data.repetition !== undefined) {
        saveMode = MathMax(saveMode, data.repetition.index === 0 ? kSaveLater : kDontSave);
      }
      currentSuite = {
        __proto__: null,
        data,
        saveMode,
        identifier: undefined,
        passed: false,
        record: null,
        parent: currentSuite,
        children: [],
        hasFailedDescendant: false,
      };
      if (originalSuite?.children) {
        ArrayPrototypePush(originalSuite.children, currentSuite);
      }
      if (!currentSuite.parent) {
        ArrayPrototypePush(roots, currentSuite);
      }
    }

    // Children always report before their parent, so the record is complete.
    function createRecord(node, { name, details }) {
      return {
        __proto__: null,
        name,
        children: ArrayPrototypeMap(
          ArrayPrototypeFilter(node.children, (child) => child.saveMode !== kDontSave),
          (child) => child.data,
        ),
        passed_on_attempt: details.passed_on_attempt ?? details.attempt,
        duration_ms: details.duration_ms,
      };
    }

    function saveRecord(node) {
      if (node.record !== null) {
        obj[node.identifier] = node.record;
      }
    }

    function saveSubtree(node) {
      if (node.saveMode === kDontSave) {
        return;
      }
      for (let i = 0; i < node.children.length; i++) {
        saveSubtree(node.children[i]);
      }
      saveRecord(node);
    }

    // Called with the last execution of a repeated test, once every execution
    // has reported. Executions are reported in order, so they are the last
    // siblings. A group nested in another group is saved with the outer group.
    function completeGroup(last, { count, groupId }) {
      if ((last.parent?.saveMode ?? kSaveNow) !== kSaveNow) {
        return;
      }
      const executions = ArrayPrototypeSlice(last.parent?.children ?? roots, -count);
      if (executions.length !== count ||
          !ArrayPrototypeEvery(executions, (e) => e.passed && e.data.repetition?.groupId === groupId)) {
        return;
      }
      saveSubtree(executions[0]);
    }

    for await (const { type, data } of source) {
      let currentTest;
      if (type === 'test:start') {
        startTest(data);
      } else if (type === 'test:fail' || type === 'test:pass') {
        if (!currentSuite) {
          startTest({ __proto__: null, name: 'root', nesting: 0 });
        }
        if (currentSuite.data.name !== data.name || currentSuite.data.nesting !== data.nesting) {
          startTest(data);
        }
        currentTest = currentSuite;
        if (currentSuite?.data.nesting === data.nesting) {
          currentSuite = currentSuite.parent;
        }
      }


      if (type === 'test:pass' || type === 'test:fail') {
        if (type === 'test:fail') {
          for (let t = currentTest.parent; t !== null; t = t.parent) {
            t.hasFailedDescendant = true;
          }
        }
        currentTest.passed = type === 'test:pass' && !currentTest.hasFailedDescendant;
        const { repetition } = data;
        if (currentTest.passed && currentTest.saveMode !== kDontSave) {
          currentTest.record = createRecord(currentTest, data);
        } else if ((currentTest.parent?.saveMode ?? kSaveNow) === kDontSave) {
          continue;
        } else if (repetition !== undefined && repetition.index > 0) {
          if (repetition.index === repetition.count - 1) {
            completeGroup(currentTest, repetition);
          }
          continue;
        }
        currentTest.identifier = getIdentifier(data);
        if (currentTest.saveMode === kSaveNow) {
          saveRecord(currentTest);
        }
      }
    }

    ArrayPrototypePush(previousRuns, obj);
    writeFileSync(globalOptions.rerunFailuresFilePath, JSONStringify(previousRuns, null, 2), 'utf8');
  };
};

module.exports = {
  __proto__: null,
  reportReruns,
};
