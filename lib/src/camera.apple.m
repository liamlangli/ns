#include "camera.h"
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <TargetConditionals.h>

#if TARGET_OS_VISION
i32 camera_permission(void) { return 2; }
void camera_request_permission(void) {}
ns_bool camera_open(i32 position, i32 fps) { (void)position; (void)fps; return false; }
void camera_close(void) {}
i32 camera_status(void) { return -1; }
ns_bool camera_read_rgba(u8 *data, i32 capacity, camera_frame *info) { (void)data; (void)capacity; (void)info; return false; }
ns_bool camera_record_start(const char *path) { (void)path; return false; }
void camera_record_stop(void) {}
i32 camera_record_status(void) { return -1; }
f64 camera_record_duration(void) { return 0; }
const char *camera_last_error(void) { return "Camera capture is not supported on visionOS"; }
#else
// Queue owns AVFoundation objects. The monitor protects only the published
// snapshot/status: no blocking AVFoundation operation runs while holding it.
@interface NSCameraCapture : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, strong) AVCaptureSession *session;
@property(nonatomic, strong) AVAssetWriter *writer;
@property(nonatomic, strong) AVAssetWriterInput *writerInput;
@property(nonatomic, strong) NSMutableData *rgba;
@property(nonatomic, copy) NSString *error;
@property(nonatomic) camera_frame frame;
@property(nonatomic) NSInteger state;
@property(nonatomic) NSInteger recordState;
@property(nonatomic) CMTime firstTime;
@property(nonatomic) double duration;
@property(nonatomic) BOOL recording;
@property(nonatomic) BOOL finishing;
- (void)finishRecording;
- (void)interrupted:(NSNotification *)note;
@end
static NSCameraCapture *camera;
static dispatch_queue_t camera_queue;
static void camera_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        camera = [[NSCameraCapture alloc] init];
        camera_queue = dispatch_queue_create("ns.camera.capture", DISPATCH_QUEUE_SERIAL);
    });
}
static void camera_error(NSString *message) {
    @synchronized(camera) { camera.error = message ?: @"Camera operation failed"; }
}
@implementation NSCameraCapture
- (void)interrupted:(NSNotification *)note {
    dispatch_async(camera_queue, ^{
        if (note.object != self.session) return;
        BOOL fatal = [note.name isEqualToString:AVCaptureSessionRuntimeErrorNotification];
        [self finishRecording];
        @synchronized(self) {
            self.state = fatal ? -1 : 3;
            self.error = fatal ? @"Camera runtime error; close and reopen the camera" : @"Camera interrupted; close and reopen when foreground";
        }
    });
}
- (void)finishRecording {
    if (!self.recording || self.finishing) return;
    self.recording = NO;
    AVAssetWriter *writer = self.writer;
    if (writer.status != AVAssetWriterStatusWriting) {
        [writer cancelWriting];
        self.writer = nil;
        self.writerInput = nil;
        @synchronized(self) { self.recordState = -1; self.error = @"No video frames were recorded"; }
        return;
    }
    self.finishing = YES;
    [self.writerInput markAsFinished];
    @synchronized(self) { self.recordState = 2; }
    [writer finishWritingWithCompletionHandler:^{
        dispatch_async(camera_queue, ^{
            self.writer = nil;
            self.writerInput = nil;
            self.finishing = NO;
            @synchronized(self) {
                self.recordState = writer.status == AVAssetWriterStatusCompleted ? 3 : -1;
                if (self.recordState == -1) self.error = writer.error.localizedDescription ?: @"Could not save video";
            }
        });
    }];
}
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    (void)output; (void)connection;
    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample);
    if (!pixel) return;
    CMTime time = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!CMTIME_IS_NUMERIC(time)) return;
    size_t width = CVPixelBufferGetWidth(pixel), height = CVPixelBufferGetHeight(pixel);
    if (width == 0 || height == 0 || width > 1920 || height > 1920) return;
    if (self.recording) {
        if (self.writer.status == AVAssetWriterStatusUnknown) {
            NSDictionary *settings = @{AVVideoCodecKey: AVVideoCodecTypeH264,
                AVVideoWidthKey: @(width), AVVideoHeightKey: @(height)};
            self.writerInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
            self.writerInput.expectsMediaDataInRealTime = YES;
            if (![self.writer canAddInput:self.writerInput]) {
                [self.writer cancelWriting];
            } else {
                [self.writer addInput:self.writerInput];
                if ([self.writer startWriting]) {
                    self.firstTime = time;
                    [self.writer startSessionAtSourceTime:time];
                }
            }
        }
        if (self.writer.status != AVAssetWriterStatusWriting) {
            camera_error(self.writer.error.localizedDescription ?: @"Could not start video encoder");
            self.recording = NO;
            @synchronized(self) { self.recordState = -1; }
        } else if (self.writerInput.readyForMoreMediaData) {
            if (![self.writerInput appendSampleBuffer:sample]) {
                camera_error(self.writer.error.localizedDescription ?: @"Video encoder failed");
                self.recording = NO;
                @synchronized(self) { self.recordState = -1; }
            } else {
                @synchronized(self) { self.duration = CMTimeGetSeconds(CMTimeSubtract(time, self.firstTime)); }
            }
        }
    }
    if (CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
    const uint8_t *base = CVPixelBufferGetBaseAddress(pixel);
    size_t stride = CVPixelBufferGetBytesPerRow(pixel);
    @synchronized(self) {
        if (!self.rgba) self.rgba = [[NSMutableData alloc] init];
        self.rgba.length = width * height * 4;
        uint8_t *dest = self.rgba.mutableBytes;
        for (size_t y = 0; y < height; y++) {
            const uint8_t *row = base + stride * y;
            for (size_t x = 0; x < width; x++) {
                size_t d = (y * width + x) * 4, s = x * 4;
                dest[d] = row[s + 2]; dest[d + 1] = row[s + 1];
                dest[d + 2] = row[s]; dest[d + 3] = 255;
            }
        }
        self.frame = (camera_frame){(i32)width, (i32)height, self.frame.sequence + 1, CMTimeGetSeconds(time)};
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}
@end

i32 camera_permission(void) {
    AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    return status == AVAuthorizationStatusAuthorized ? 1 : (status == AVAuthorizationStatusNotDetermined ? 0 : 2);
}
void camera_request_permission(void) {
    camera_init();
    if (![[NSBundle mainBundle] objectForInfoDictionaryKey:@"NSCameraUsageDescription"]) {
        camera_error(@"Camera access needs an app bundle with NSCameraUsageDescription; use ns project");
        return;
    }
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        if (!granted) camera_error(@"Camera permission denied; enable it in Settings");
    }];
}
ns_bool camera_open(i32 position, i32 fps) {
    camera_init();
    if ((position != 0 && position != 1) || (fps != 15 && fps != 30)) {
        camera_error(@"Expected back/front camera and 15 or 30 fps"); return false;
    }
    if (camera_permission() != 1) { camera_error(@"Camera permission is required"); return false; }
    @synchronized(camera) {
        if (camera.state != 0 && camera.state != -1) return false;
        camera.state = 1; camera.error = @"";
    }
    dispatch_async(camera_queue, ^{
        [[NSNotificationCenter defaultCenter] removeObserver:camera];
        [camera.session stopRunning];
        camera.session = nil;
        AVCaptureDevicePosition pos = position == 0 ? AVCaptureDevicePositionBack : AVCaptureDevicePositionFront;
        AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera mediaType:AVMediaTypeVideo position:pos];
#if TARGET_OS_OSX
        if (!device) device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
#endif
        NSError *error = nil;
        AVCaptureDeviceInput *input = device ? [AVCaptureDeviceInput deviceInputWithDevice:device error:&error] : nil;
        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        output.alwaysDiscardsLateVideoFrames = YES;
        output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
        [output setSampleBufferDelegate:camera queue:camera_queue];
        if (!input || ![session canAddInput:input] || ![session canAddOutput:output]) {
            camera_error(error.localizedDescription ?: @"Camera unavailable on this device");
            @synchronized(camera) { camera.state = -1; } return;
        }
        [session beginConfiguration];
        if ([session canSetSessionPreset:AVCaptureSessionPreset1280x720]) session.sessionPreset = AVCaptureSessionPreset1280x720;
        [session addInput:input]; [session addOutput:output];
        [session commitConfiguration];
        BOOL supported = NO;
        for (AVFrameRateRange *range in device.activeFormat.videoSupportedFrameRateRanges) {
            if (fps >= range.minFrameRate && fps <= range.maxFrameRate) supported = YES;
        }
        if (!supported || ![device lockForConfiguration:&error]) {
            camera_error(error.localizedDescription ?: @"Requested frame rate unavailable");
            @synchronized(camera) { camera.state = -1; } return;
        }
        device.activeVideoMinFrameDuration = CMTimeMake(1, fps);
        device.activeVideoMaxFrameDuration = CMTimeMake(1, fps);
        [device unlockForConfiguration];
        AVCaptureConnection *connection = [output connectionWithMediaType:AVMediaTypeVideo];
#if TARGET_OS_IOS && !TARGET_OS_VISION
        if (@available(iOS 17.0, *)) {
            if ([connection isVideoRotationAngleSupported:90]) connection.videoRotationAngle = 90;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            if (connection.isVideoOrientationSupported) connection.videoOrientation = AVCaptureVideoOrientationPortrait;
#pragma clang diagnostic pop
        }
#endif
        if (connection.isVideoMirroringSupported) {
            connection.automaticallyAdjustsVideoMirroring = NO; connection.videoMirrored = NO;
        }
        camera.session = session;
        [[NSNotificationCenter defaultCenter] addObserver:camera selector:@selector(interrupted:) name:AVCaptureSessionWasInterruptedNotification object:session];
        [[NSNotificationCenter defaultCenter] addObserver:camera selector:@selector(interrupted:) name:AVCaptureSessionRuntimeErrorNotification object:session];
        [session startRunning];
        @synchronized(camera) { camera.state = session.isRunning ? 2 : -1; }
        if (!session.isRunning) camera_error(@"Camera failed to start");
    });
    return true;
}
void camera_close(void) {
    camera_init();
    dispatch_async(camera_queue, ^{
        [camera finishRecording];
        [[NSNotificationCenter defaultCenter] removeObserver:camera];
        [camera.session stopRunning]; camera.session = nil;
        @synchronized(camera) { camera.state = 0; camera.rgba = nil; }
    });
}
i32 camera_status(void) { camera_init(); @synchronized(camera) { return (i32)camera.state; } }
ns_bool camera_read_rgba(u8 *data, i32 capacity, camera_frame *info) {
    camera_init();
    @synchronized(camera) {
        if (!data || !info || !camera.rgba || capacity < 0 || (NSUInteger)capacity < camera.rgba.length || camera.frame.sequence <= info->sequence) return false;
        memcpy(data, camera.rgba.bytes, camera.rgba.length); *info = camera.frame; return true;
    }
}
ns_bool camera_record_start(const char *path) {
    camera_init();
    NSString *name = path ? [NSString stringWithUTF8String:path] : nil;
    if (!name.length || !name.isAbsolutePath || ![name.pathExtension.lowercaseString isEqualToString:@"mp4"]) {
        camera_error(@"Recording requires an absolute .mp4 path"); return false;
    }
    @synchronized(camera) {
        if (camera.state != 2 || camera.recordState == 1 || camera.recordState == 2) return false;
        camera.recordState = 1; camera.duration = 0; camera.error = @"";
    }
    dispatch_async(camera_queue, ^{
        if (!camera.session.isRunning || camera.finishing) {
            @synchronized(camera) { camera.recordState = -1; camera.error = @"Camera stopped before recording started"; }
            return;
        }
        NSError *error = nil;
        camera.writer = [[AVAssetWriter alloc] initWithURL:[NSURL fileURLWithPath:name] fileType:AVFileTypeMPEG4 error:&error];
        camera.recording = camera.writer != nil;
        if (!camera.recording) {
            camera_error(error.localizedDescription);
            @synchronized(camera) { camera.recordState = -1; }
        }
    });
    return true;
}
void camera_record_stop(void) { camera_init(); dispatch_async(camera_queue, ^{ [camera finishRecording]; }); }
i32 camera_record_status(void) { camera_init(); @synchronized(camera) { return (i32)camera.recordState; } }
f64 camera_record_duration(void) { camera_init(); @synchronized(camera) { return camera.duration; } }
const char *camera_last_error(void) {
    static _Thread_local char message[1024];
    camera_init(); @synchronized(camera) { snprintf(message, sizeof(message), "%s", camera.error.UTF8String ?: ""); }
    return message;
}

#endif

#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
#import <ARKit/ARKit.h>
static ARSession *tracking_session;
static ARFrame *room_still;
static unsigned still_generation;
static BOOL still_pending, still_failed;

void camera_tracking_cancel_photo(void) {
    ++still_generation;
#if !__has_feature(objc_arc)
    [room_still release];
#endif
    room_still = nil;
    still_pending = still_failed = NO;
}
enum { room_depth_side = 64 };
static f32 room_zoom = 1.f;
static i32 room_view = CAMERA_ROOM_WIDE;

// Video remains optional for clients linking only the camera feature.
extern ns_bool gpu_metal_import_pixel_plane(u32 slot, void *pixel, i32 plane,
                                           const char *name) __attribute__((weak_import));

static ARVideoFormat *room_video_format(i32 choice) {
    NSArray<ARVideoFormat *> *formats = ARWorldTrackingConfiguration.supportedVideoFormats;
    AVCaptureDeviceType lens;
    switch (choice) {
    case CAMERA_ROOM_WIDE:
    case CAMERA_ROOM_CROP_2X: lens = AVCaptureDeviceTypeBuiltInWideAngleCamera; break;
    case CAMERA_ROOM_ULTRAWIDE: lens = AVCaptureDeviceTypeBuiltInUltraWideCamera; break;
    case CAMERA_ROOM_TELEPHOTO: lens = AVCaptureDeviceTypeBuiltInTelephotoCamera; break;
    default: return nil;
    }
    if (@available(iOS 16.0, *)) {
        for (ARVideoFormat *format in formats) {
            if (format.captureDevicePosition == AVCaptureDevicePositionBack &&
                [format.captureDeviceType isEqualToString:lens] &&
                format.isRecommendedForHighResolutionFrameCapturing) return format;
        }
    }
    for (ARVideoFormat *format in formats) {
        if (format.captureDevicePosition == AVCaptureDevicePositionBack &&
            [format.captureDeviceType isEqualToString:lens]) return format;
    }
    if (choice == CAMERA_ROOM_WIDE || choice == CAMERA_ROOM_CROP_2X) return formats.firstObject;
    return nil;
}

i32 camera_tracking_room_views(void) {
    if (!ARWorldTrackingConfiguration.isSupported || !room_video_format(CAMERA_ROOM_WIDE)) return 0;
    i32 choices = CAMERA_ROOM_WIDE | CAMERA_ROOM_CROP_2X;
    if (room_video_format(CAMERA_ROOM_ULTRAWIDE)) choices |= CAMERA_ROOM_ULTRAWIDE;
    if (room_video_format(CAMERA_ROOM_TELEPHOTO)) choices |= CAMERA_ROOM_TELEPHOTO;
    return choices;
}

i32 camera_tracking_room_view(void) { return tracking_session ? room_view : 0; }

static ns_bool tracking_open(ns_bool room, i32 choice) {
    if (!ARWorldTrackingConfiguration.isSupported || camera_permission() != 1) return false;
    ARWorldTrackingConfiguration *config = [[ARWorldTrackingConfiguration alloc] init];
    if (room && choice != 0) {
        ARVideoFormat *format = room_video_format(choice);
        if (!format) return false;
        config.videoFormat = format;
    }
    if (room && [ARWorldTrackingConfiguration supportsFrameSemantics:ARFrameSemanticSceneDepth]) {
        config.frameSemantics |= ARFrameSemanticSceneDepth;
    }
    if (!tracking_session) tracking_session = [[ARSession alloc] init];
    room_view = choice ? choice : CAMERA_ROOM_WIDE;
    room_zoom = room_view == CAMERA_ROOM_CROP_2X ? 2.f : 1.f;
    camera_tracking_cancel_photo();
    [tracking_session runWithConfiguration:config options:ARSessionRunOptionResetTracking];
    return true;
}
ns_bool camera_tracking_open(void) { return tracking_open(false, 0); }
ns_bool camera_tracking_open_room(void) { return tracking_open(true, 0); }
ns_bool camera_tracking_open_room_view(i32 choice) { return tracking_open(true, choice); }
void camera_tracking_close(void) {
    camera_tracking_cancel_photo();
    [tracking_session pause];
    tracking_session = nil;
}
ns_bool camera_tracking_room_video(u32 luma, u32 chroma, f32 *info, i32 info_count) {
    if (!info || info_count < 9 || !gpu_metal_import_pixel_plane) return false;
    ARFrame *frame = tracking_session.currentFrame;
    if (!frame) return false;
    CVPixelBufferRef pixel = frame.capturedImage;
    OSType type = CVPixelBufferGetPixelFormatType(pixel);
    ns_bool full = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    if (!full && type != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) return false;
    size_t width = CVPixelBufferGetWidth(pixel), height = CVPixelBufferGetHeight(pixel);
    if (!width || !height ||
        !gpu_metal_import_pixel_plane(luma, pixel, 0, "room camera luma") ||
        !gpu_metal_import_pixel_plane(chroma, pixel, 1, "room camera chroma")) return false;
    info[0] = (f32)height / (f32)width;
    info[1] = room_zoom;
    info[2] = full ? 0.f : 16.f / 255.f;
    info[3] = full ? 1.f : 255.f / 219.f;
    info[4] = full ? 1.f : 255.f / 224.f;
    CFTypeRef matrix = CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, NULL);
    f32 kr = .2126f, kb = .0722f;
    if (matrix && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
        kr = .299f;
        kb = .114f;
    } else if (matrix && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_2020)) {
        kr = .2627f;
        kb = .0593f;
    }
    if (matrix) CFRelease(matrix);
    f32 kg = 1.f - kr - kb;
    info[5] = 2.f * (1.f - kr);
    info[6] = 2.f * kb * (1.f - kb) / kg;
    info[7] = 2.f * kr * (1.f - kr) / kg;
    info[8] = 2.f * (1.f - kb);
    return true;
}

static void tracking_depth(ARDepthData *sample, u8 *out, f32 zoom) {
    memset(out, 0, 2 * room_depth_side * room_depth_side);
    CVPixelBufferRef depth = sample.depthMap, confidence = sample.confidenceMap;
    if (!depth || !confidence ||
        CVPixelBufferGetPixelFormatType(depth) != kCVPixelFormatType_DepthFloat32 ||
        CVPixelBufferGetPixelFormatType(confidence) != kCVPixelFormatType_OneComponent8 ||
        CVPixelBufferLockBaseAddress(depth, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
    if (CVPixelBufferLockBaseAddress(confidence, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        size_t width = CVPixelBufferGetWidth(depth), height = CVPixelBufferGetHeight(depth);
        if (width == CVPixelBufferGetWidth(confidence) && height == CVPixelBufferGetHeight(confidence)) {
            const u8 *meters = CVPixelBufferGetBaseAddress(depth);
            const u8 *levels = CVPixelBufferGetBaseAddress(confidence);
            size_t depth_stride = CVPixelBufferGetBytesPerRow(depth);
            size_t confidence_stride = CVPixelBufferGetBytesPerRow(confidence);
            for (size_t y = 0; y < room_depth_side; y++) for (size_t x = 0; x < room_depth_side; x++) {
                size_t u = (size_t)(width * (.5 + (((y + .5) / room_depth_side) - .5) / zoom));
                size_t v = height - 1 - (size_t)(height * (.5 + (((x + .5) / room_depth_side) - .5) / zoom));
                f32 d = ((const f32 *)(meters + v * depth_stride))[u];
                u8 level = levels[v * confidence_stride + u];
                if (level < ARConfidenceLevelMedium || !(d >= .2f && d <= 8.f)) continue;
                u16 value = (u16)(d * 1000.f + .5f);
                if (level == ARConfidenceLevelHigh) value |= 0x8000;
                size_t i = 2 * (y * room_depth_side + x);
                out[i] = (u8)value;
                out[i + 1] = (u8)(value >> 8);
            }
        }
        CVPixelBufferUnlockBaseAddress(confidence, kCVPixelBufferLock_ReadOnly);
    }
    CVPixelBufferUnlockBaseAddress(depth, kCVPixelBufferLock_ReadOnly);
}

static void tracking_pose(ARFrame *frame, i32 side, f32 *pose, f32 zoom, ns_bool room) {
    CGSize resolution = frame.camera.imageResolution;
    double w = resolution.width, h = resolution.height;
    double scale_u = (room ? w : MIN(w, h)) / (side * zoom);
    double scale_v = (room ? h : MIN(w, h)) / (side * zoom);
    matrix_float4x4 t = frame.camera.transform;
    for (int i = 0; i < 3; i++) {
        pose[i] = t.columns[1][i]; pose[3+i] = -t.columns[0][i];
        pose[6+i] = t.columns[2][i]; pose[9+i] = t.columns[3][i];
    }
    matrix_float3x3 k = frame.camera.intrinsics;
    pose[12] = k.columns[1][1] / scale_v;
    pose[13] = k.columns[0][0] / scale_u;
    pose[14] = (side - 1) * .5 - (k.columns[2][1] - (h - 1) * .5) / scale_v;
    pose[15] = (side - 1) * .5 + (k.columns[2][0] - (w - 1) * .5) / scale_u;
}

f64 camera_tracking_room_pose(f32 *pose, i32 count, i32 side) {
    ARFrame *frame = tracking_session.currentFrame;
    if (!frame || !pose || count < 16 || side <= 0 || frame.camera.trackingState != ARTrackingStateNormal) return 0;
    tracking_pose(frame, side, pose, room_zoom, true);
    return frame.timestamp;
}

static f64 tracking_sample(ARFrame *frame, u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count,
                           f64 after, ns_bool room) {
    if (!rgb || !pose || pose_count < 16 || side < 1 || side > 2048 || capacity < side * side * 3) return 0;
    if (room && capacity < side * side * 3 + 2 * room_depth_side * room_depth_side) return 0;
    if (!frame || frame.timestamp <= after) return 0;
    CVPixelBufferRef buf = frame.capturedImage;
    OSType pixel_format = CVPixelBufferGetPixelFormatType(buf);
    ns_bool full = pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    if ((!full && pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) ||
        CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return 0;
    size_t w = CVPixelBufferGetWidth(buf), h = CVPixelBufferGetHeight(buf);
    if (w < 2 || h < 2) {
        CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
        return 0;
    }
    f32 zoom = room ? room_zoom : 1.f;
    double scale_u = (double)(room ? w : MIN(w, h)) / (side * zoom);
    double scale_v = (double)(room ? h : MIN(w, h)) / (side * zoom);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(buf, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(buf, 1);
    const u8 *yp = CVPixelBufferGetBaseAddressOfPlane(buf, 0), *cp = CVPixelBufferGetBaseAddressOfPlane(buf, 1);
    double max_u = (double)(w - 1), max_v = (double)(h - 1);
    for (int y = 0; y < side; y++) for (int x = 0; x < side; x++) {
        // Sample four quarter-pixel locations across the output footprint.
        // This reduces aliasing in small textures during AR image decimation.
        double centerU = w * .5 + (y + .5 - side * .5) * scale_u;
        double centerV = h * .5 - (x + .5 - side * .5) * scale_v;
        size_t u0 = (size_t)fmin(max_u, fmax(0.0, centerU - .25 * scale_u));
        size_t u1 = (size_t)fmin(max_u, fmax(0.0, centerU + .25 * scale_u));
        size_t v0 = (size_t)fmin(max_v, fmax(0.0, centerV - .25 * scale_v));
        size_t v1 = (size_t)fmin(max_v, fmax(0.0, centerV + .25 * scale_v));
        double l = .25 * (yp[v0 * ys + u0] + yp[v0 * ys + u1] +
                          yp[v1 * ys + u0] + yp[v1 * ys + u1]);
        const u8 *c00 = cp + (v0 / 2) * cs + (u0 / 2) * 2;
        const u8 *c01 = cp + (v0 / 2) * cs + (u1 / 2) * 2;
        const u8 *c10 = cp + (v1 / 2) * cs + (u0 / 2) * 2;
        const u8 *c11 = cp + (v1 / 2) * cs + (u1 / 2) * 2;
        double cb = .25 * (c00[0] + c01[0] + c10[0] + c11[0]) - 128;
        double cr = .25 * (c00[1] + c01[1] + c10[1] + c11[1]) - 128;
        if (!full) {
            l = (l - 16.0) * (255.0 / 219.0);
            cb *= 255.0 / 224.0;
            cr *= 255.0 / 224.0;
        }
        u8 *p = rgb + 3 * (y * side + x);
        p[0] = (u8)fmin(255, fmax(0, l + 1.402 * cr));
        p[1] = (u8)fmin(255, fmax(0, l - .344136 * cb - .714136 * cr));
        p[2] = (u8)fmin(255, fmax(0, l + 1.772 * cb));
    }
    CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    tracking_pose(frame, side, pose, zoom, room);
    if (room && frame.camera.trackingState == ARTrackingStateNormal) {
        tracking_depth(frame.sceneDepth, rgb + side * side * 3, zoom);
    }
    return frame.camera.trackingState == ARTrackingStateNormal ? frame.timestamp : -frame.timestamp;
}
f64 camera_tracking_preview(u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after) {
    return tracking_sample(tracking_session.currentFrame, rgb, capacity, side, pose, pose_count, after, false);
}
f64 camera_tracking_room(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after) {
    return tracking_sample(tracking_session.currentFrame, sample, capacity, side, pose, pose_count, after, true);
}
f64 camera_tracking_room_photo(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 count, f64 after) {
    if (still_pending) return 0;
    if (still_failed || room_still) {
        // Keep ownership through RGB, calibration and feature extraction.
        ARFrame *frame = room_still;
        f64 t = tracking_sample(frame, sample, capacity, side, pose, count, after, true);
        if (t > 0 && count >= 18) pose[17] = (f32)frame.camera.exposureDuration;
        // Optional preview-only range from tracked features in the photo frustum.
        if (t > 0 && count >= 17) {
            ARPointCloud *cloud = frame.rawFeaturePoints;
            matrix_float4x4 view = simd_inverse(frame.camera.transform);
            unsigned bins[81] = {0}, hits = 0;
            for (NSUInteger i = 0; i < cloud.count; i++) {
                vector_float4 point = simd_mul(view, simd_make_float4(cloud.points[i], 1.f));
                float d = -point.z;
                if (!(d >= .2f && d <= 8.f)) continue;
                float x = pose[14] + pose[12] * point.y / d;
                float y = pose[15] + pose[13] * point.x / d;
                if (x < 0 || x >= side || y < 0 || y >= side) continue;
                bins[(int)(d * 10)]++;
                hits++;
            }
            pose[16] = 3.f;
            unsigned sum = 0;
            for (int i = 2; hits && i <= 80; i++) {
                sum += bins[i];
                if (sum * 2 >= hits) { pose[16] = .1f * i; break; }
            }
        }
        f64 result = t;
        if (!frame) result = -1;
        else if (frame.timestamp <= after) result = -2;
        else if (t < 0) result = -3;
        else if (t == 0) result = -4;
        camera_tracking_cancel_photo();
        return result;
    }
    if (@available(iOS 16.0, *)) {
        if (!tracking_session) return -1;
        unsigned generation = ++still_generation;
        still_pending = YES;
        [tracking_session captureHighResolutionFrameWithCompletion:^(ARFrame *frame, NSError *error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (generation != still_generation) return;
                still_pending = NO;
                still_failed = error != nil || !frame;
                // Generated iOS projects also build this file without ARC.
                // The completion block only owns the frame until it returns.
                room_still = still_failed ? nil : frame;
#if !__has_feature(objc_arc)
                [room_still retain];
#endif
            });
        }];
        return 0;
    }
    return -1;
}
#else
void camera_tracking_cancel_photo(void) {}
f64 camera_tracking_room_pose(f32 *pose, i32 count, i32 side) {
    (void)pose; (void)count; (void)side; return 0;
}
f64 camera_tracking_room_photo(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 count, f64 after) {
    (void)sample; (void)capacity; (void)side; (void)pose; (void)count; (void)after; return -1;
}
ns_bool camera_tracking_open(void) { return false; }
ns_bool camera_tracking_open_room(void) { return false; }
i32 camera_tracking_room_views(void) { return 0; }
i32 camera_tracking_room_view(void) { return 0; }
ns_bool camera_tracking_open_room_view(i32 choice) { (void)choice; return false; }
ns_bool camera_tracking_room_video(u32 luma, u32 chroma, f32 *info, i32 info_count) {
    (void)luma; (void)chroma; (void)info; (void)info_count; return false;
}
void camera_tracking_close(void) {}
f64 camera_tracking_preview(u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after) {
    (void)rgb; (void)capacity; (void)side; (void)pose; (void)pose_count; (void)after; return 0;
}
f64 camera_tracking_room(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after) {
    return camera_tracking_preview(sample, capacity, side, pose, pose_count, after);
}
#endif

f64 camera_tracking_read(u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after) {
#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
    ARFrame *frame = tracking_session.currentFrame;
    if (!frame || frame.camera.trackingState != ARTrackingStateNormal) return 0;
    return tracking_sample(frame, rgb, capacity, side, pose, pose_count, after, false);
#else
    return camera_tracking_preview(rgb, capacity, side, pose, pose_count, after);
#endif
}
