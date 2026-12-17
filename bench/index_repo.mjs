// SPDX-License-Identifier: AGPL-3.0-or-later
// Real-corpus indexing benchmark, driven through the actual live MCP
// interface (spawn kaarne.exe, one `index` tools/call per file over stdio) -
// not a throwaway in-process target. Exists specifically to answer "does
// indexing a real several-hundred-file repository need a worker thread
// (Threadix)?" with real numbers instead of extrapolation.
//
// Usage: node bench/index_repo.mjs <repo-dir> <glob-ext> [--embed]
//   node bench/index_repo.mjs C:/work/proj .gd
//   node bench/index_repo.mjs C:/work/proj .gd --embed
//
// --embed requires KAARNE_EMBEDDING_BASE_URL/_MODEL/_DIMENSIONS to already be
// set in the environment this script runs in (it does not set them itself).
// Results (NDJSON, one line per file: path, requestMs, symbolCount,
// hasError) are written to bench/results/<timestamp>.ndjson, gitignored.

import { spawn } from "node:child_process";
import { readFileSync, readdirSync, statSync, mkdirSync, writeFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const kaarneExe = path.join(here, "..", "build", "kaarne.exe");

function walk(dir, ext, out) {
    for (const entry of readdirSync(dir)) {
        const full = path.join(dir, entry);
        const st = statSync(full);
        if (st.isDirectory()) {
            if (entry === ".git" || entry === "build" || entry.startsWith("cmake-build") || entry === "_deps") continue;
            walk(full, ext, out);
        } else if (entry.endsWith(ext)) {
            out.push(full);
        }
    }
    return out;
}

function languageFor(ext) {
    if (ext === ".gd") return "gdscript";
    if ([".cpp", ".cc", ".cxx", ".hpp", ".hh", ".hxx", ".h"].includes(ext)) return "cpp";
    throw new Error(`no language mapping for extension ${ext}`);
}

async function main() {
    const [, , repoDir, ext, flag] = process.argv;
    if (!repoDir || !ext) {
        console.error("usage: node bench/index_repo.mjs <repo-dir> <ext> [--embed]");
        process.exit(1);
    }
    const embed = flag === "--embed";
    if (embed && (!process.env.KAARNE_EMBEDDING_BASE_URL || !process.env.KAARNE_EMBEDDING_MODEL || !process.env.KAARNE_EMBEDDING_DIMENSIONS)) {
        console.error("--embed requires KAARNE_EMBEDDING_BASE_URL/_MODEL/_DIMENSIONS already set in the environment");
        process.exit(1);
    }

    const files = walk(repoDir, ext, []);
    console.log(`found ${files.length} ${ext} files under ${repoDir}`);
    console.log(`embedding provider: ${embed ? "ON (" + process.env.KAARNE_EMBEDDING_MODEL + ")" : "off"}`);

    const child = spawn(kaarneExe, [], { stdio: ["pipe", "pipe", "inherit"] });
    let buffer = "";
    const pending = new Map();
    let nextId = 1;

    child.stdout.on("data", (chunk) => {
        buffer += chunk.toString("utf8");
        let idx;
        while ((idx = buffer.indexOf("\n")) !== -1) {
            const line = buffer.slice(0, idx).trim();
            buffer = buffer.slice(idx + 1);
            if (!line) continue;
            const msg = JSON.parse(line);
            const resolver = pending.get(msg.id);
            if (resolver) {
                pending.delete(msg.id);
                resolver(msg);
            }
        }
    });

    function call(method, params) {
        const id = nextId++;
        return new Promise((resolve) => {
            pending.set(id, resolve);
            child.stdin.write(JSON.stringify({ jsonrpc: "2.0", id, method, params }) + "\n");
        });
    }

    await call("initialize", {});

    const results = [];
    const overallStart = process.hrtime.bigint();
    for (const file of files) {
        const content = readFileSync(file, "utf8");
        const relPath = path.relative(repoDir, file).replace(/\\/g, "/");
        const start = process.hrtime.bigint();
        const response = await call("tools/call", {
            name: "index",
            arguments: { path: relPath, content, language: languageFor(ext), repo: repoDir },
        });
        const requestMs = Number(process.hrtime.bigint() - start) / 1e6;
        const sc = response.result?.structuredContent;
        results.push({
            path: relPath,
            requestMs,
            symbolCount: sc?.symbolCount ?? null,
            hasError: sc?.hasError ?? null,
            error: response.error?.message ?? null,
        });
        if (results.length % 100 === 0) {
            console.log(`  ${results.length}/${files.length} indexed...`);
        }
    }
    const overallMs = Number(process.hrtime.bigint() - overallStart) / 1e6;

    child.stdin.end();
    child.kill();

    const sorted = results.map((r) => r.requestMs).sort((a, b) => a - b);
    const sum = sorted.reduce((a, b) => a + b, 0);
    const errors = results.filter((r) => r.error || r.hasError);

    console.log("");
    console.log(`total wall time: ${(overallMs / 1000).toFixed(2)}s for ${files.length} files`);
    console.log(`per-file request time: min=${sorted[0].toFixed(1)}ms median=${sorted[Math.floor(sorted.length / 2)].toFixed(1)}ms max=${sorted[sorted.length - 1].toFixed(1)}ms mean=${(sum / sorted.length).toFixed(1)}ms`);
    console.log(`errors: ${errors.length}/${files.length}`);
    if (errors.length > 0) {
        console.log("first 5 errors:", errors.slice(0, 5));
    }

    const resultsDir = path.join(here, "results");
    mkdirSync(resultsDir, { recursive: true });
    const stamp = new Date().toISOString().replace(/[:.]/g, "-");
    const outFile = path.join(resultsDir, `${stamp}-${embed ? "embed" : "noembed"}.ndjson`);
    writeFileSync(outFile, results.map((r) => JSON.stringify(r)).join("\n") + "\n");
    console.log(`raw per-file results written to ${outFile}`);
}

main();
