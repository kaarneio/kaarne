// SPDX-License-Identifier: AGPL-3.0-or-later
// One-off interactive check for index_directory cancellation: confirms
// task_status(action="cancel") actually stops the background worker between
// files (not at the end), that task_status then reports a terminal
// `cancelled` status, and that the process exits promptly at stdin EOF
// instead of blocking on the worker finishing the whole tree. Not part of
// the regular test suite - a manual probe, same spirit as bg_task_check.mjs.
import { spawn } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const kaarneExe = path.join(here, "..", "build", "kaarne.exe");

const [, , targetDir, ext] = process.argv;
if (!targetDir || !ext) {
    console.error("usage: node bench/cancel_check.mjs <dir> <ext>");
    process.exit(1);
}

const child = spawn(kaarneExe, [], { stdio: ["pipe", "pipe", "inherit"] });

let buffer = "";
const pending = new Map();
let nextId = 1;

child.stdout.on("data", (chunk) => {
    buffer += chunk.toString();
    let idx;
    while ((idx = buffer.indexOf("\n")) !== -1) {
        const line = buffer.slice(0, idx);
        buffer = buffer.slice(idx + 1);
        if (!line.trim()) continue;
        const msg = JSON.parse(line);
        if (msg.id !== undefined && pending.has(msg.id)) {
            const { resolve } = pending.get(msg.id);
            pending.delete(msg.id);
            resolve(msg);
        }
    }
});

function call(method, params) {
    const id = nextId++;
    return new Promise((resolve) => {
        pending.set(id, { resolve });
        child.stdin.write(JSON.stringify({ jsonrpc: "2.0", id, method, params }) + "\n");
    });
}

function sleep(ms) {
    return new Promise((r) => setTimeout(r, ms));
}

const t0 = Date.now();

await call("initialize", {});

const started = await call("tools/call", { name: "index_directory", arguments: { path: targetDir, extension: ext } });
console.log(`[${Date.now() - t0}ms] index_directory returned:`, JSON.stringify(started.result.structuredContent));
const taskId = started.result.structuredContent.taskId;

// Let it run briefly so it's genuinely mid-tree, not cancelling before it
// even started the first file.
await sleep(300);

const cancelResult = await call("tools/call", { name: "task_status", arguments: { taskId, action: "cancel" } });
const afterCancel = cancelResult.result.structuredContent;
console.log(`[${Date.now() - t0}ms] cancel requested; immediate status: ${afterCancel.status} ${afterCancel.filesProcessed}/${afterCancel.filesTotal}`);

let finalStatus = null;
let filesProcessedAtCancel = null;
for (let i = 0; i < 30; i++) {
    await sleep(200);
    const status = await call("tools/call", { name: "task_status", arguments: { taskId } });
    const sc = status.result.structuredContent;
    console.log(`[${Date.now() - t0}ms] task_status: ${sc.status} ${sc.filesProcessed}/${sc.filesTotal} current=${sc.currentFile}`);
    if (sc.status !== "running") {
        finalStatus = sc.status;
        filesProcessedAtCancel = sc.filesProcessed;
        break;
    }
}

console.log(`\n=== RESULT ===`);
console.log(`final status: ${finalStatus} (expected "cancelled")`);
console.log(`files processed before stopping: ${filesProcessedAtCancel} (expected: > 0 and well short of total — confirms it stopped BETWEEN files, not at the end)`);

const tExitRequest = Date.now();
child.stdin.end();
child.on("exit", (code) => {
    console.log(`[${Date.now() - t0}ms] process exited with code ${code} (${Date.now() - tExitRequest}ms after stdin EOF — expected: fast, not blocked on the full tree finishing)`);
});
