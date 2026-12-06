#!/usr/bin/env node
// Bridge between Claude Desktop (MCP over stdio) and the control interface of a running
// OrcaSlicer BambuLocal (MCP over HTTP on 127.0.0.1). OrcaSlicer writes its port and access token
// to claude_control.json in its data folder while "Allow control by Claude" is on; this bridge
// reads that file for every request, so OrcaSlicer may start, stop or restart at any time.
// No dependencies: it runs on the Node.js that Claude Desktop ships.
'use strict';

const fs = require('fs');
const http = require('http');
const os = require('os');
const path = require('path');
const readline = require('readline');

const SERVER_NAME = 'orcaslicer-bambulocal';
const PROTOCOL_VERSIONS = ['2025-11-25', '2025-06-18', '2025-03-26', '2024-11-05'];
const NOT_RUNNING =
  'OrcaSlicer is not reachable. Start OrcaSlicer (BambuLocal) and check that ' +
  '"Allow control by Claude" is enabled in Preferences > Online > Claude.';

function controlDir() {
  if (process.env.ORCASLICER_CONTROL_DIR) return process.env.ORCASLICER_CONTROL_DIR;
  const home = os.homedir();
  switch (process.platform) {
    case 'win32':
      return path.join(process.env.APPDATA || path.join(home, 'AppData', 'Roaming'), 'OrcaSlicer');
    case 'darwin':
      return path.join(home, 'Library', 'Application Support', 'OrcaSlicer');
    default:
      return path.join(process.env.XDG_CONFIG_HOME || path.join(home, '.config'), 'OrcaSlicer');
  }
}

function readJson(name) {
  try {
    return JSON.parse(fs.readFileSync(path.join(controlDir(), name), 'utf8'));
  } catch (err) {
    return null;
  }
}

function send(message) {
  process.stdout.write(JSON.stringify(message) + '\n');
}

function log(text) {
  process.stderr.write('[orcaslicer] ' + text + '\n');
}

// Posts one JSON-RPC message to OrcaSlicer. Resolves with the parsed answer, or null for a
// notification. Rejects with an Error whose `unreachable` flag is set when OrcaSlicer is not there.
function forward(message) {
  return new Promise((resolve, reject) => {
    const state = readJson('claude_control.json');
    if (!state || !state.port || !state.token) {
      const err = new Error(NOT_RUNNING);
      err.unreachable = true;
      reject(err);
      return;
    }
    const body = JSON.stringify(message);
    const req = http.request(
      {
        host: '127.0.0.1',
        port: state.port,
        path: '/mcp',
        method: 'POST',
        headers: {
          'Content-Type': 'application/json',
          Accept: 'application/json',
          Authorization: 'Bearer ' + state.token,
          'Content-Length': Buffer.byteLength(body),
        },
      },
      (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () => {
          const text = Buffer.concat(chunks).toString('utf8');
          if (res.statusCode === 202 || text.length === 0) {
            resolve(null);
            return;
          }
          if (res.statusCode !== 200) {
            const err = new Error('OrcaSlicer answered HTTP ' + res.statusCode + ': ' + text);
            // A wrong token means the file belongs to an OrcaSlicer that is gone.
            err.unreachable = res.statusCode === 401;
            reject(err);
            return;
          }
          try {
            resolve(JSON.parse(text));
          } catch (err) {
            reject(new Error('OrcaSlicer sent an invalid answer: ' + err.message));
          }
        });
      }
    );
    // Slicing a large plate can take many minutes.
    req.setTimeout(60 * 60 * 1000, () => req.destroy(new Error('OrcaSlicer did not answer within an hour')));
    req.on('error', (err) => {
      const e = new Error(NOT_RUNNING + ' (' + err.message + ')');
      e.unreachable = true;
      reject(e);
    });
    req.end(body);
  });
}

function initializeResult(params) {
  const requested = params && params.protocolVersion;
  const cache = readJson('claude_control_tools.json');
  return {
    protocolVersion: PROTOCOL_VERSIONS.includes(requested) ? requested : PROTOCOL_VERSIONS[0],
    capabilities: { tools: { listChanged: false } },
    serverInfo: { name: SERVER_NAME, version: (cache && cache.version) || '0' },
    instructions: (cache && cache.instructions) || 'Controls the running OrcaSlicer (BambuLocal).',
  };
}

async function handle(message) {
  const isRequest = message && message.id !== undefined && message.id !== null;
  const method = message && message.method;

  if (!isRequest) return; // notifications (initialized, cancelled) need no answer
  const reply = (result) => send({ jsonrpc: '2.0', id: message.id, result });
  const fail = (code, text) => send({ jsonrpc: '2.0', id: message.id, error: { code, message: text } });

  // Answered here, so Claude Desktop can start the extension while OrcaSlicer is closed.
  if (method === 'initialize') return reply(initializeResult(message.params));
  if (method === 'ping') return reply({});

  try {
    const answer = await forward(message);
    if (answer) send(answer);
  } catch (err) {
    if (method === 'tools/list') {
      const cache = readJson('claude_control_tools.json');
      return reply({ tools: (cache && cache.tools) || [] });
    }
    if (method === 'tools/call') {
      return reply({ content: [{ type: 'text', text: err.message }], isError: true });
    }
    if (method === 'resources/list') return reply({ resources: [] });
    if (method === 'prompts/list') return reply({ prompts: [] });
    log(err.message);
    fail(-32603, err.message);
  }
}

const input = readline.createInterface({ input: process.stdin, terminal: false });
input.on('line', (line) => {
  if (!line.trim()) return;
  let message;
  try {
    message = JSON.parse(line);
  } catch (err) {
    send({ jsonrpc: '2.0', id: null, error: { code: -32700, message: 'Parse error' } });
    return;
  }
  const messages = Array.isArray(message) ? message : [message];
  for (const m of messages) handle(m).catch((err) => log(err.stack || String(err)));
});
input.on('close', () => process.exit(0));
