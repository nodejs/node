'use strict';

// Locks the file at process.argv[2], reports it, and then waits forever.

const fs = require('fs');

fs.lockSync(fs.openSync(process.argv[2], 'r+'));
process.stdout.write('locked');
setInterval(() => {}, 1000);
