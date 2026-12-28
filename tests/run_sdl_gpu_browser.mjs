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
    if (req.url === "/canvas-probe")
    {
        res.setHeader("Content-Type", "text/html");
        res.end("<!doctype html><canvas width=320 height=240></canvas>");
        return;
    }
    if (req.url === "/favicon.ico")
    {
        res.writeHead(204).end();
        return;
    }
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
const origin = "http://127.0.0.1:" + server.address().port;
const launch = {
    headless: process.env.PS2_WEB_TEST_HEADED !== "1"
};
const common = ["--enable-unsafe-webgpu", "--disable-gpu-watchdog"];
const candidates = [
    { name: "SwiftShader", args: [...common, "--use-webgpu-adapter=swiftshader",
        "--use-angle=swiftshader", "--enable-unsafe-swiftshader"] },
    { name: "Mesa Vulkan", args: [...common, "--use-angle=vulkan",
        "--enable-features=Vulkan", "--disable-vulkan-surface"] },
    { name: "default compositor", args: common }
];

// Independently exercise the same canvas usage as SDL before the Wasm tests.
// A failing environment is never counted as successful SDL qualification.
async function probe(candidate)
{
    const instance = await chromium.launch({ ...launch, args: candidate.args });
    try
    {
        const page = await instance.newPage();
        await page.goto(origin + "/canvas-probe");
        return await page.evaluate(async () => {
            const run = async () => {
                if (!navigator.gpu) throw new Error("WebGPU unavailable");
                const adapter = await navigator.gpu.requestAdapter();
                if (!adapter) throw new Error("no GPU adapter");
                const device = await adapter.requestDevice();
                const canvas = document.querySelector("canvas");
                const context = canvas.getContext("webgpu");
                if (!context) throw new Error("no canvas context");
                const format = navigator.gpu.getPreferredCanvasFormat();
                // Read the canvas texture in the same GPU submission as the
                // clear. An await may allow the compositor to expire the
                // current texture before a subsequent canvas snapshot.
                const readback = device.createBuffer({
                    size: 256, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ
                });
                for (const size of [[320, 240], [480, 270]])
                {
                    canvas.width = size[0];
                    canvas.height = size[1];
                    device.pushErrorScope("validation");
                    context.configure({ device, format, alphaMode: "opaque",
                        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC });
                    const texture = context.getCurrentTexture();
                    const encoder = device.createCommandEncoder();
                    encoder.beginRenderPass({ colorAttachments: [{
                        view: texture.createView(), loadOp: "clear",
                        storeOp: "store", clearValue: [1, 0, 0, 1]
                    }] }).end();
                    encoder.copyTextureToBuffer(
                        { texture, origin: [Math.floor(size[0] / 2), Math.floor(size[1] / 2), 0] },
                        { buffer: readback, bytesPerRow: 256, rowsPerImage: 1 },
                        [1, 1, 1]);
                    device.queue.submit([encoder.finish()]);
                    await readback.mapAsync(GPUMapMode.READ);
                    const pixel = Array.from(new Uint8Array(readback.getMappedRange(), 0, 4));
                    readback.unmap();
                    const error = await device.popErrorScope();
                    if (error) throw new Error(error.message);
                    const red = format.startsWith("bgra") ? 2 : 0;
                    const blue = 2 - red;
                    if (pixel[red] < 240 || pixel[1] > 15 || pixel[blue] > 15 || pixel[3] !== 255)
                        throw new Error("canvas texture pixel mismatch at " + size.join("x") + ": " + pixel);
                    await new Promise(requestAnimationFrame);
                }
                readback.destroy();
                context.unconfigure();
                device.destroy();
                return { format, adapter: adapter.info.description || adapter.info.architecture };
            };
            return Promise.race([
                run(),
                new Promise((_, reject) => setTimeout(() => reject(new Error("canvas probe timeout")), 15000))
            ]);
        });
    }
    finally
    {
        await instance.close();
    }
}

let browser;
try
{
    let selected;
    for (const candidate of candidates)
    {
        try
        {
            const info = await probe(candidate);
            console.log("Canvas preflight passed:", candidate.name, info);
            selected = candidate;
            break;
        }
        catch (error)
        {
            console.error("Canvas preflight failed:", candidate.name, error.message);
        }
    }
    assert.ok(selected, "No Chromium configuration passed independent WebGPU canvas presentation");
    for (const [file, marker] of [
        ["sdl_gpu_web_test.html", "SDL_GPU browser offscreen regressions passed"],
        ["sdl_gpu_web_present_test.html", "SDL_GPU browser presentation and resize passed"]
    ])
    {
        // Give each fixture an independent GPU process. CI uses a real X11
        // window to avoid headless Chromium's canvas/shared-image failure.
        browser = await chromium.launch({ ...launch, args: selected.args });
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
