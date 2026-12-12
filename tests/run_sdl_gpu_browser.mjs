// Run game-independent SDL_GPU tests in a real cross-origin-isolated browser.
import assert from "node:assert/strict";
import { createReadStream, statSync } from "node:fs";
import { createServer } from "node:http";
import { createRequire } from "node:module";
import { resolve, sep, extname } from "node:path";

const root = resolve(process.argv[2] || "build/qualification-web");
const require = createRequire(resolve(process.env.PS2_PLAYWRIGHT_DIR || ".", "package.json"));
const { chromium } = require("playwright");

const mime = { ".html": "text/html", ".js": "text/javascript", ".wasm": "application/wasm", ".data": "application/octet-stream" };
const server = createServer((req, res) =>
{
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
    try
    {
        const path = resolve(root, "." + decodeURIComponent(new URL(req.url, "http://localhost").pathname));
        if (!path.startsWith(root + sep) || !statSync(path).isFile())
        {
            throw new Error("Not a test file");
        }
        res.setHeader("Content-Type", mime[extname(path)] || "application/octet-stream");
        createReadStream(path).pipe(res);
    }
    catch
    {
        res.writeHead(404).end();
    }
});
await new Promise((done) => server.listen(0, "127.0.0.1", done));
let browser;
try
{
    const origin = "http://127.0.0.1:" + server.address().port;
    for (const [file, marker] of [
        ["sdl_gpu_web_test.html", "SDL_GPU browser offscreen regressions passed"],
        ["sdl_gpu_web_present_test.html", "SDL_GPU browser presentation and resize passed"]
    ])
    {
        // Give each fixture an independent GPU process. CI uses a real X11
        // window to avoid headless Chromium's canvas/shared-image failure.
        browser = await chromium.launch({
            headless: process.env.PS2_WEB_TEST_HEADED !== "1",
            args: ["--enable-unsafe-webgpu", "--use-webgpu-adapter=swiftshader",
                   "--use-angle=swiftshader", "--enable-unsafe-swiftshader",
                   "--disable-gpu-watchdog"]
        });
        const page = await browser.newPage();
        try
        {
            page.on("console", (msg) => console.log(file + ": " + msg.text()));
            page.on("pageerror", (error) => console.error(file + ": " + (error.stack || error.message)));
            page.on("crash", () => console.error(file + ": renderer process crashed"));
            let successMarker = false;
            page.on("console", (msg) => {
                if (msg.text().includes(marker)) successMarker = true;
            });
            const completed = page.waitForEvent("console", {
                predicate: (msg) => msg.text().startsWith("SDL_GPU_BROWSER_RESULT="),
                timeout: 180000
            });
            const failed = page.waitForEvent("pageerror", { timeout: 0 }).then((error) => { throw error; });
            const result = Promise.race([completed, failed]);
            // Attach a handler before navigation so an early failure cannot become
            // an unhandled rejection while the Wasm loads.
            result.catch(() => {});
            await page.goto(origin + "/" + file);
            const capabilities = await page.evaluate(() => ({
                isolated: crossOriginIsolated,
                jspi: typeof WebAssembly.Suspending === "function" && typeof WebAssembly.promising === "function",
                webgpu: !!navigator.gpu
            }));
            assert.deepEqual(capabilities, { isolated: true, jspi: true, webgpu: true });
            const message = await result;
            assert.equal(message.text(), "SDL_GPU_BROWSER_RESULT=0", file + " returned a failure");
            assert.ok(successMarker, file + " did not report successful qualification");
            console.log(file + ": required success marker and zero exit status observed");
        }
        finally
        {
            await page.close();
            await browser.close();
            browser = undefined;
        }
    }
}
finally
{
    if (browser) await browser.close();
    server.close();
}
