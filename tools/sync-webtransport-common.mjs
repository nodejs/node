#!/usr/bin/env node

import console from 'node:console';
import fs from 'node:fs';
import path from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

const MARKER = '// === SHARED WEBTRANSPORT COMMON CODE ===';
const SELF_NAME = path.basename(fileURLToPath(import.meta.url));
const DEST_DIR = path.resolve(
  path.dirname(fileURLToPath(import.meta.url)),
  '..',
  'lib',
  'internal',
  'webtransport',
  'common',
);

function printUsage() {
  console.log(
    `Usage: node ${SELF_NAME} <sourceDir> [--check] [--dry-run]\n\n` +
    `Syncs shared webtransport common code (everything from "${MARKER}" to EOF)\n` +
    `from <sourceDir> into ${DEST_DIR}.`,
  );
}

function collectJsFiles(dir, baseDir = dir) {
  const results = [];
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      results.push(...collectJsFiles(full, baseDir));
    } else if (entry.isFile() && entry.name.endsWith('.js')) {
      results.push(path.relative(baseDir, full));
    }
  }
  return results;
}

function normalizeEol(text) {
  return text.replace(/\r\n/g, '\n');
}

function applyEol(text, eol) {
  return eol === '\r\n' ? text.replace(/\n/g, '\r\n') : text;
}

const args = process.argv.slice(2);
if (args.includes('-h') || args.includes('--help')) {
  printUsage();
  process.exit(0);
}

const checkOnly = args.includes('--check');
const dryRun = args.includes('--dry-run');
const positional = args.filter((a) => !a.startsWith('-'));

if (positional.length !== 1) {
  printUsage();
  process.exit(1);
}

const srcDir = path.resolve(process.cwd(), positional[0]);
if (!fs.existsSync(srcDir) || !fs.statSync(srcDir).isDirectory()) {
  console.error(`Error: source directory does not exist: ${srcDir}`);
  process.exit(1);
}

const destFiles = collectJsFiles(DEST_DIR);
let changed = 0;
let errors = 0;

for (const rel of destFiles) {
  let srcPath = path.join(srcDir, rel);
  if (rel === 'index.js' && !fs.existsSync(srcPath)) {
    srcPath = path.join(srcDir, '..', 'index.js');
  }
  const destPath = path.join(DEST_DIR, rel);

  if (!fs.existsSync(srcPath)) {
    continue;
  }

  const srcRaw = fs.readFileSync(srcPath, 'utf8');
  const destRaw = fs.readFileSync(destPath, 'utf8');
  const destEol = destRaw.includes('\r\n') ? '\r\n' : '\n';

  const srcNorm = normalizeEol(srcRaw);
  const destNorm = normalizeEol(destRaw);

  const srcIdx = srcNorm.indexOf(MARKER);
  const destIdx = destNorm.indexOf(MARKER);

  if ((srcIdx === -1) !== (destIdx === -1)) {
    console.error(
      `Error: marker mismatch in ${rel} ` +
      `(source ${srcIdx === -1 ? 'missing' : 'has'} marker, ` +
      `destination ${destIdx === -1 ? 'missing' : 'has'} marker).`,
    );
    errors++;
    continue;
  }

  const nextNorm = srcIdx === -1 ?
    srcNorm :
    destNorm.slice(0, destIdx) + srcNorm.slice(srcIdx);

  if (nextNorm === destNorm) {
    continue;
  }

  changed++;
  if (checkOnly) {
    console.log(`OUT OF SYNC: ${rel}`);
  } else if (dryRun) {
    console.log(`WOULD UPDATE: ${rel}`);
  } else {
    fs.writeFileSync(destPath, applyEol(nextNorm, destEol), 'utf8');
    console.log(`UPDATED: ${rel}`);
  }
}

if (errors > 0) {
  process.exit(1);
}

if (checkOnly) {
  if (changed > 0) {
    console.error(`${changed} file(s) out of sync.`);
    process.exit(1);
  }
  console.log('All shared webtransport common files are in sync.');
} else if (changed === 0) {
  console.log('Already in sync (0 files updated).');
}
