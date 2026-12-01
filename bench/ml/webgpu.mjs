// Invoked by the compute parity browser harness with the same emitted shaders.
export async function benchmarkMatmul(shaders, specialize) {
  const spec = await (await fetch('/bench/case.json')).json();
  const adapter = await navigator.gpu.requestAdapter();
  if (!adapter) throw new Error('WebGPU benchmark adapter unavailable');
  const features = ['shader-f16', 'timestamp-query'].filter(name => adapter.features.has(name));
  const device = await adapter.requestDevice({ requiredFeatures: features });
  const nativeF16 = device.features.has('shader-f16');
  const timestamps = device.features.has('timestamp-query');
  const [rows, , columns, , , outputStride] = spec.dims;
  const outputBytes = rows * outputStride * Float32Array.BYTES_PER_ELEMENT;
  const rootWords = new Float32Array(spec.dims);
  const buffer = (size, usage) => device.createBuffer({ size, usage });
  const root = buffer(4096, GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST);
  const output = buffer(outputBytes, GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC);
  const readback = buffer(outputBytes, GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST);
  const query = timestamps ? device.createQuerySet({ type: 'timestamp', count: 2 }) : null;
  const resolved = timestamps ? buffer(16, GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC) : null;
  const elapsed = timestamps ? buffer(16, GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST) : null;
  const jobs = [];
  device.pushErrorScope('validation');
  for (const { format, entry } of spec.variants) {
    const [aData, bData] = await Promise.all(['a', 'b'].map(async field => {
      const response = await fetch('/bench/' + format + '-' + field + '.bin');
      if (!response.ok) throw new Error('Missing matmul input');
      return response.arrayBuffer();
    }));
    const a = buffer(aData.byteLength, GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST);
    const b = buffer(bData.byteLength, GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST);
    const source = [...shaders.values()].find(shader => shader.name === entry).wgsl;
    for (const typedF16 of format === 'f16' && nativeF16 ? [true, false] : [false]) {
      const module = device.createShaderModule({ code: specialize(source, format === "f16" ? typedF16 : nativeF16) });
      const pipeline = await device.createComputePipelineAsync({ layout: 'auto', compute: { module, entryPoint: entry } });
      const bindings = device.createBindGroup({ layout: pipeline.getBindGroupLayout(0), entries: [
        { binding: 2, resource: { buffer: root } },
        { binding: 7, resource: { buffer: a } },
        { binding: 8, resource: { buffer: b } },
        { binding: 9, resource: { buffer: output } },
      ] });
      const decode = format === 'f16' ? (typedF16 ? 'shader-f16' : 'unpack2x16float') :
                     format === 'bf16' ? 'integer widen' :
                     format === 'fp4' ? 'E2M1 nibble' : 'f32';
      jobs.push({ format, decode, a, b, aData, bData, pipeline, bindings, gpu_ms: [], e2e_ms: [] });
    }
  }
  const error = await device.popErrorScope();
  if (error) throw new Error(error.message);

  function encode(command, job, timed) {
    const pass = command.beginComputePass(timed ? {
      timestampWrites: { querySet: query, beginningOfPassWriteIndex: 0, endOfPassWriteIndex: 1 },
    } : {});
    pass.setPipeline(job.pipeline);
    pass.setBindGroup(0, job.bindings);
    pass.dispatchWorkgroups(Math.ceil(columns / 8), Math.ceil(rows / 8));
    pass.end();
  }

  for (let round = -3; round < spec.rounds; round++) {
    for (let i = 0; i < jobs.length; i++) {
      const job = jobs[(i + round + 3) % jobs.length];
      const start = performance.now();
      device.queue.writeBuffer(job.a, 0, job.aData);
      device.queue.writeBuffer(job.b, 0, job.bData);
      device.queue.writeBuffer(root, 0, rootWords);
      const command = device.createCommandEncoder();
      encode(command, job, false);
      command.copyBufferToBuffer(output, 0, readback, 0, outputBytes);
      device.queue.submit([command.finish()]);
      await readback.mapAsync(GPUMapMode.READ);
      const host = new Float32Array(readback.getMappedRange()).slice();
      readback.unmap();
      const wall = performance.now() - start;
      if (!Number.isFinite(host[0])) throw new Error('Non-finite WebGPU readback');

      let gpu = null;
      if (timestamps) {
        const kernel = device.createCommandEncoder();
        encode(kernel, job, true);
        kernel.resolveQuerySet(query, 0, 2, resolved, 0);
        kernel.copyBufferToBuffer(resolved, 0, elapsed, 0, 16);
        device.queue.submit([kernel.finish()]);
        await elapsed.mapAsync(GPUMapMode.READ);
        const [begin, end] = new BigUint64Array(elapsed.getMappedRange());
        elapsed.unmap();
        if (end > begin) gpu = Number(end - begin) / 1e6;
      }
      if (round >= 0) {
        job.e2e_ms.push(wall);
        job.gpu_ms.push(gpu);
      }
    }
  }
  const { vendor, architecture, device: deviceId, description, isFallbackAdapter } = adapter.info;
  return {
    device: { vendor, architecture, deviceId, description, isFallbackAdapter },
    timestamps,
    crossOriginIsolated,
    results: jobs.map(({ format, decode, gpu_ms, e2e_ms }) => ({ format, decode, gpu_ms, e2e_ms })),
  };
}
