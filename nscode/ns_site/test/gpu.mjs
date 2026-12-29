// These inputs are generated from .ns by the project's ns_shader transpiler.
export async function checkSamples(device, check) {
    const shader = async path => {
        const response = await fetch('/' + path)
        const module = device.createShaderModule({code: await response.text()})
        const log = await module.getCompilationInfo()
        for (const m of log.messages) check(m.type !== 'error', m.message)
        return module
    }
    const [vertex, fragment, compute] = await Promise.all(['vertex', 'halton', 'gelu'].map(shader))
    const strip = await device.createRenderPipelineAsync({
        layout: 'auto', vertex: {module: vertex, entryPoint: 'vs_strip'},
        fragment: {module: fragment, entryPoint: 'halton', targets: [{format: 'rgba8unorm'}]}
    })
    const kernel = await device.createComputePipelineAsync({
        layout: 'auto', compute: {module: compute, entryPoint: 'gelu'}
    })
    const count = 512 * 8
    const values = Float32Array.from({length: count}, (_, i) => (i - count / 2) / 256)
    const size = values.byteLength
    const input = device.createBuffer({size, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST})
    const output = device.createBuffer({size, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC})
    const read = device.createBuffer({size: size + 256, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST})
    const image = device.createTexture({size: [64, 1], format: 'rgba8unorm',
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC})
    device.queue.writeBuffer(input, 0, values)
    const encoder = device.createCommandEncoder()
    const pass = encoder.beginRenderPass({colorAttachments: [
        {view: image.createView(), loadOp: 'clear', storeOp: 'store'}
    ]})
    pass.setPipeline(strip)
    pass.draw(3)
    pass.end()
    const dispatch = encoder.beginComputePass()
    dispatch.setPipeline(kernel)
    dispatch.setBindGroup(0, device.createBindGroup({
        layout: kernel.getBindGroupLayout(0),
        entries: [{binding: 7, resource: {buffer: input}}, {binding: 8, resource: {buffer: output}}]
    }))
    dispatch.dispatchWorkgroups(64, 1)
    dispatch.end()
    encoder.copyBufferToBuffer(output, 0, read, 0, size)
    encoder.copyTextureToBuffer({texture: image}, {buffer: read, offset: size, bytesPerRow: 256}, [64, 1])
    device.queue.submit([encoder.finish()])
    await read.mapAsync(GPUMapMode.READ)
    const memory = read.getMappedRange()
    const result = new Float32Array(memory, 0, count)
    let maxError = 0
    for (let i = 0; i < count; i++) {
        const x = values[i]
        const expected = x * 0.5 * (1 + Math.tanh(Math.sqrt(2 / Math.PI) * (x + 0.044715 * x ** 3)))
        maxError = Math.max(maxError, Math.abs(result[i] - expected))
    }
    check(maxError < 0.00001, 'GELU mismatch ' + maxError)
    const bytes = new Uint8Array(memory, size)
    for (let i = 0; i < 64; i++) {
        for (const base of [2, 3]) {
            let sum = 0
            let scale = 1 / base
            for (let q = i; q; q = Math.floor(q / base)) {
                sum += (q % base) * scale
                scale /= base
            }
            check(Math.abs(bytes[4 * i + base - 2] - 255 * sum) <= 1, 'Halton mismatch ' + i)
        }
    }
    read.unmap()
    for (const resource of [read, input, output, image]) resource.destroy()
    return {geluMaxError: maxError, geluInputs: count, haltonPixels: 64}
}
