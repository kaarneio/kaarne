// SPDX-License-Identifier: AGPL-3.0-or-later
// One-off interactive check for index_directory + task_status: confirms the
// background job actually progresses over real time, and that interactive
// requests sent while it's running get answered immediately rather than
// waiting behind it. Not part of the regular test suite - a manual probe.
import { spawn } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const kaarneExe = path.join(here, "..", "build", "kaarne.exe");

const [, , targetDir, ext] = process.argv;
if (!targetDir || !ext) {
    console.error("usage: node bench/bg_task_check.mjs <dir> <ext>");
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

const pingResult = await call("tools/call", { name: "ping", arguments: { message: "responsive?" } });
console.log(`[${Date.now() - t0}ms] ping (sent right after) returned:`, JSON.stringify(pingResult.result));

for (let i = 0; i < 30; i++) {
    await sleep(500);
    const status = await call("tools/call", { name: "task_status", arguments: { taskId } });
    const sc = status.result.structuredContent;
    console.log(`[${Date.now() - t0}ms] task_status: ${sc.status} ${sc.filesProcessed}/${sc.filesTotal} errors=${sc.filesErrored} current=${sc.currentFile}`);
    if (sc.status !== "running") {
        break;
    }
}

child.stdin.end();
child.on("exit", (code) => {
    console.log(`[${Date.now() - t0}ms] process exited with code ${code}`);
});
