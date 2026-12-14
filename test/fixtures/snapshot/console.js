const {
  setDeserializeMainFunction,
} = require('v8').startupSnapshot;

function printConsoleTypes() {
  const types = Object.keys(console).map((key) => [key, typeof console[key]]);
  console.log(JSON.stringify(types));
}

printConsoleTypes();
setDeserializeMainFunction(printConsoleTypes);
