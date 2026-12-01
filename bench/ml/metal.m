#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <time.h>

static void require(BOOL condition, NSString *message) {
    if (condition) return;
    fprintf(stderr, "%s\n", message.UTF8String);
    exit(1);
}

static double now_ms(void) {
    struct timespec clock;
    clock_gettime(CLOCK_MONOTONIC, &clock);
    return clock.tv_sec * 1000.0 + clock.tv_nsec / 1000000.0;
}

static NSData *read_file(NSString *dir, NSString *name) {
    NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
    require(data != nil, [@"Cannot read " stringByAppendingString:name]);
    return data;
}

static void wait_completed(id<MTLCommandBuffer> command) {
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted, command.error.localizedDescription ?: @"Metal command failed");
}

static void encode_matmul(id<MTLCommandBuffer> command, NSDictionary *job, id<MTLBuffer> root,
                          NSUInteger columns, NSUInteger rows) {
    id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:job[@"pipeline"]];
    [encoder setBuffer:root offset:0 atIndex:0];
    [encoder setBuffer:job[@"a"] offset:0 atIndex:3];
    [encoder setBuffer:job[@"b"] offset:0 atIndex:4];
    [encoder setBuffer:job[@"c"] offset:0 atIndex:5];
    [encoder dispatchThreadgroups:MTLSizeMake((columns + 7) / 8, (rows + 7) / 8, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        require(argc == 2, @"usage: matmul-metal <benchmark data directory>");
        NSString *dir = [NSString stringWithUTF8String:argv[1]];
        NSDictionary *spec = [NSJSONSerialization JSONObjectWithData:read_file(dir, @"case.json") options:0 error:nil];
        NSArray *dims = spec[@"dims"];
        require(dims.count == 6, @"Invalid benchmark dimensions");
        NSUInteger rows = [dims[0] unsignedIntegerValue], columns = [dims[2] unsignedIntegerValue];
        NSUInteger c_bytes = rows * [dims[5] unsignedIntegerValue] * sizeof(float);
        float root_words[6];
        for (int i = 0; i < 6; ++i) root_words[i] = [dims[i] floatValue];

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, @"No Metal device");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> root = [device newBufferWithLength:sizeof(root_words) options:MTLResourceStorageModeShared];
        memcpy(root.contents, root_words, sizeof(root_words));
        id<MTLBuffer> download = [device newBufferWithLength:c_bytes options:MTLResourceStorageModeShared];
        NSMutableData *host_result = [NSMutableData dataWithLength:c_bytes];

        NSMutableArray *jobs = [NSMutableArray array];
        for (NSDictionary *variant in spec[@"variants"]) {
            NSString *format = variant[@"format"];
            NSData *a_input = read_file(dir, [format stringByAppendingString:@"-a.bin"]);
            NSData *b_input = read_file(dir, [format stringByAppendingString:@"-b.bin"]);
            NSString *source = [[NSString alloc] initWithData:read_file(dir, [format stringByAppendingString:@".msl"])
                                                    encoding:NSUTF8StringEncoding];
            NSError *error = nil;
            id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
            require(library != nil, error.localizedDescription);
            id<MTLFunction> function = [library newFunctionWithName:variant[@"entry"]];
            require(function != nil, @"Compute entry missing");
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
            require(pipeline != nil, error.localizedDescription);
            id<MTLBuffer> a = [device newBufferWithLength:a_input.length options:MTLResourceStorageModePrivate];
            id<MTLBuffer> b = [device newBufferWithLength:b_input.length options:MTLResourceStorageModePrivate];
            id<MTLBuffer> c = [device newBufferWithLength:c_bytes options:MTLResourceStorageModePrivate];
            id<MTLBuffer> a_upload = [device newBufferWithLength:a_input.length options:MTLResourceStorageModeShared];
            id<MTLBuffer> b_upload = [device newBufferWithLength:b_input.length options:MTLResourceStorageModeShared];
            [jobs addObject:@{@"format": format, @"pipeline": pipeline, @"a": a, @"b": b, @"c": c,
                @"a_input": a_input, @"b_input": b_input, @"a_upload": a_upload, @"b_upload": b_upload,
                @"gpu_ms": [NSMutableArray array], @"e2e_ms": [NSMutableArray array]}];
        }

        const int warmup = 3, rounds = [spec[@"rounds"] intValue];
        for (int round = -warmup; round < rounds; ++round) {
            @autoreleasepool {
                for (NSUInteger i = 0; i < jobs.count; ++i) {
                    NSDictionary *job = jobs[(i + round + warmup) % jobs.count];
                    id<MTLBuffer> a = job[@"a"], b = job[@"b"], c = job[@"c"];
                    id<MTLBuffer> a_upload = job[@"a_upload"], b_upload = job[@"b_upload"];
                    NSData *a_input = job[@"a_input"], *b_input = job[@"b_input"];

                    double start = now_ms();
                    memcpy(a_upload.contents, a_input.bytes, a_input.length);
                    memcpy(b_upload.contents, b_input.bytes, b_input.length);
                    memcpy(root.contents, root_words, sizeof(root_words));
                    id<MTLCommandBuffer> end_to_end = [queue commandBuffer];
                    id<MTLBlitCommandEncoder> upload = [end_to_end blitCommandEncoder];
                    [upload copyFromBuffer:a_upload sourceOffset:0 toBuffer:a destinationOffset:0 size:a_input.length];
                    [upload copyFromBuffer:b_upload sourceOffset:0 toBuffer:b destinationOffset:0 size:b_input.length];
                    [upload endEncoding];
                    encode_matmul(end_to_end, job, root, columns, rows);
                    id<MTLBlitCommandEncoder> readback = [end_to_end blitCommandEncoder];
                    [readback copyFromBuffer:c sourceOffset:0 toBuffer:download destinationOffset:0 size:c_bytes];
                    [readback endEncoding];
                    wait_completed(end_to_end);
                    memcpy(host_result.mutableBytes, download.contents, c_bytes);
                    double wall = now_ms() - start;
                    require(isfinite(*(const float *)host_result.bytes), @"Non-finite Metal readback");

                    id<MTLCommandBuffer> kernel = [queue commandBuffer];
                    encode_matmul(kernel, job, root, columns, rows);
                    wait_completed(kernel);
                    double gpu = (kernel.GPUEndTime - kernel.GPUStartTime) * 1000.0;
                    if (round >= 0) {
                        [job[@"gpu_ms"] addObject:gpu > 0 ? @(gpu) : NSNull.null];
                        [job[@"e2e_ms"] addObject:@(wall)];
                    }
                }
            }
        }
        NSMutableArray *results = [NSMutableArray array];
        for (NSDictionary *job in jobs) {
            NSString *format = job[@"format"];
            NSString *decode = [format isEqualToString:@"f16"] ? @"Metal half2" :
                               [format isEqualToString:@"bf16"] ? @"integer widen" :
                               [format isEqualToString:@"fp4"] ? @"E2M1 nibble" : @"f32";
            [results addObject:@{@"format": format, @"decode": decode,
                @"gpu_ms": job[@"gpu_ms"], @"e2e_ms": job[@"e2e_ms"]}];
        }
        NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"device": device.name, @"results": results}
                                                      options:0 error:nil];
        fwrite(json.bytes, 1, json.length, stdout);
        putchar('\n');
    }
}
