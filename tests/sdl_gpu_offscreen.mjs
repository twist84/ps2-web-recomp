// Optional shader test. Read the actual CMake output, including SDL binding remaps.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";

const build = process.argv[2];
assert(build, "Expected the SDL_GPU build directory");
const { create, globals } = await import(pathToFileURL(resolve(build, "node_modules/webgpu/index.js")));
Object.assign(globalThis, globals);
const gpu = create([]);
const adapter = await gpu.requestAdapter();
assert(adapter, "No WebGPU adapter available");
console.log(adapter.info.description);
const device = await adapter.requestDevice();

function shader(name)
{
    const file = readFileSync(resolve(build, name + "_wgsl.cpp"), "utf8");
    return file.split('R"WGSL(')[1].split(')WGSL"')[0];
}

function buffer(size, usage = GPUBufferUsage.STORAGE)
{
    return device.createBuffer({ size, usage: usage | GPUBufferUsage.COPY_DST });
}

function uniform(words, size = 256)
{
    const result = buffer(size, GPUBufferUsage.UNIFORM);
    device.queue.writeBuffer(result, 0, new Uint32Array(words));
    return result;
}

function bind(pass, layouts, groups)
{
    groups.forEach((buffers, index) =>
    {
        const entries = buffers.map((buffer, binding) => ({ binding, resource: { buffer } }));
        pass.setBindGroup(index, device.createBindGroup({ layout: layouts[index], entries }));
    });
}

function layout(visibility, ...types)
{
    const entries = types.map((type, binding) => ({ binding, visibility, buffer: { type } }));
    return device.createBindGroupLayout({ entries });
}

const { COMPUTE, VERTEX, FRAGMENT } = GPUShaderStage;
const read = "read-only-storage";
const compute_layouts = [
    layout(COMPUTE, read, read, read),
    layout(COMPUTE, "storage", "storage", "storage", "storage"),
    layout(COMPUTE, "uniform")
];
const pipeline_layout = device.createPipelineLayout({ bindGroupLayouts: compute_layouts });
const render_layouts = [layout(VERTEX), layout(VERTEX), layout(FRAGMENT, read), layout(FRAGMENT, "uniform")];
const blit = device.createShaderModule({ code: shader("blit") });
const render_pipeline = await device.createRenderPipelineAsync({
    layout: device.createPipelineLayout({ bindGroupLayouts: render_layouts }),
    vertex: { module: blit, entryPoint: "vs" },
    fragment: { module: blit, entryPoint: "fs", targets: [{ format: "rgba8unorm" }] }
});

async function check_scale(scale)
{
    device.pushErrorScope("validation");
    const code = shader("gs").replace("override SCALE: u32 = 1u;", "const SCALE: u32 = " + scale + "u;");
    const module = device.createShaderModule({ code });
    const pipelines = {};
    for (const entryPoint of ["upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode"])
    {
        pipelines[entryPoint] = await device.createComputePipelineAsync({
            layout: pipeline_layout, compute: { module, entryPoint }
        });
    }

    // Non-aligned dimensions exercise partial workgroups. A distinct top-left
    // texel detects a flipped blit. Use linear offsets for the synthetic page.
    const width = 13 * scale, height = 9 * scale, samples = scale * scale;
    const base = 16, previous = base + width * height;
    const vram = buffer(8192 * samples), tables = buffer(8192), scratch = buffer((previous + width * height) * 4);
    device.queue.writeBuffer(tables, 0, Uint32Array.from({ length: 2048 }, (_, i) => 4 * i));
    device.queue.writeBuffer(vram, 0, Uint32Array.from({ length: 2048 * samples }, (_, i) => i < samples ? 0x123456 : 0x345678));
    device.queue.writeBuffer(scratch, previous * 4, new Uint32Array(width * height).fill(0xff224466));

    for (const blend of [0, 1])
    {
        const cmd = device.createCommandEncoder();
        const compute = cmd.beginComputePass();
        compute.setPipeline(pipelines.display);
        bind(compute, compute_layouts, [
            [tables, buffer(16), buffer(16)], [vram, buffer(16), scratch, buffer(16)],
            [uniform([0, 1, 0, 0, 0, 13, 9, 0, base], 48)]
        ]);
        compute.dispatchWorkgroups(Math.ceil(width / 8), Math.ceil(height / 8));
        compute.end();

        const texture = device.createTexture({
            size: [width, height], format: "rgba8unorm",
            usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC
        });
        const render = cmd.beginRenderPass({
            colorAttachments: [{ view: texture.createView(), loadOp: "clear", storeOp: "store", clearValue: [0, 0, 0, 1] }]
        });
        render.setPipeline(render_pipeline);
        bind(render, render_layouts, [[], [], [scratch], [uniform([width, height, base, previous, blend, width, height, 0])]]);
        render.draw(3);
        render.end();

        const output = buffer(256 * height, GPUBufferUsage.MAP_READ);
        cmd.copyTextureToBuffer({ texture }, { buffer: output, bytesPerRow: 256 }, [width, height]);
        device.queue.submit([cmd.finish()]);
        await output.mapAsync(GPUMapMode.READ);
        const pixels = new Uint32Array(output.getMappedRange());
        for (let y = 0; y < height; ++y)
        {
            for (let x = 0; x < width; ++x)
            {
                const corner = x < scale && y < scale;
                const expected = corner ? (blend ? 0xff1a3c5e : 0xff123456) : (blend ? 0xff2b4d6f : 0xff345678);
                assert.equal(pixels[y * 64 + x], expected, `scale=${scale} blend=${blend} pixel=(${x},${y})`);
            }
        }
        output.unmap();
    }
    assert.equal(await device.popErrorScope(), null);
    console.log(`${scale}x passed all nine pipeline builds and ${width * height * 2} pixel comparisons`);
}

try
{
    for (const scale of [1, 2, 3])
    {
        await check_scale(scale);
    }
}
finally
{
    device.destroy();
}
