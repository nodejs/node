'use strict';
const path = require('path');
const v8 = require('v8');

v8.startHeapProfile();
v8.setHeapProfileNearHeapLimit(1);
if (process.env.TEST_CWD) {
  process.chdir(process.env.TEST_CWD);
}

require(path.resolve(__dirname, 'grow.js'));
