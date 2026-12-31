#include "audio.h"

#include <TargetConditionals.h>
#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#include <stdatomic.h>

#if TARGET_OS_IOS || (defined(TARGET_OS_VISION) && TARGET_OS_VISION)
#define AUDIO_SESSION 1
#else
#define AUDIO_SESSION 0
#endif

#define AUDIO_MAX_ASSETS 255
#define AUDIO_MAX_VOICES 64

#if __has_feature(objc_arc)
#define AUDIO_RELEASE(object) ((void)0)
#else
#define AUDIO_RELEASE(object) [(object) release]
#endif

typedef struct audio_asset {
    NSData *data;
    AVAudioPlayer *player;
    i32 kind;
    i32 generation;
    u32 serial;
    f64 volume;
#if AUDIO_SESSION
    bool volume_pending;
#endif
} audio_asset;

// A voice is reclaimed once it has started and is no longer playing. A
// finished AVAudioPlayer rewinds currentTime to 0, so the player itself cannot
// tell a finished voice from one whose asynchronous start is still queued.
typedef struct audio_voice {
    AVAudioPlayer *player;
    i32 handle;
    bool started;
    bool paused;
} audio_voice;

static audio_asset audio_assets[AUDIO_MAX_ASSETS];
static audio_voice audio_voices[AUDIO_MAX_VOICES];
static NSObject *audio_mutex;
static f64 audio_master_volume = 1.0;
static char audio_error[512];
#if AUDIO_SESSION
static atomic_bool audio_session_live;
#endif

static NSObject *audio_lock(void) {
    @synchronized([NSObject class]) {
        if (!audio_mutex) audio_mutex = [[NSObject alloc] init];
    }
    return audio_mutex;
}

static f64 audio_clamp_volume(f64 volume) {
    if (volume < 0.0) return 0.0;
    if (volume > 1.0) return 1.0;
    return volume;
}

static void audio_clear_error(void) {
    audio_error[0] = '\0';
}

static void audio_set_error(NSString *message) {
    const char *utf8 = message ? [message UTF8String] : "unknown audio error";
    snprintf(audio_error, sizeof(audio_error), "%s", utf8 ? utf8 : "unknown audio error");
}

static i32 audio_make_handle(i32 index, i32 generation) {
    return (generation << 8) | (index + 1);
}

static audio_asset *audio_asset_for_handle(i32 handle) {
    if (handle <= 0) return NULL;
    i32 index = (handle & 0xff) - 1;
    i32 generation = handle >> 8;
    if (index < 0 || index >= AUDIO_MAX_ASSETS) return NULL;
    audio_asset *asset = &audio_assets[index];
    if (!asset->data || asset->generation != generation) return NULL;
    return asset;
}

static NSURL *audio_url_for_path(const char *path) {
    if (!path || !path[0]) return nil;
    NSString *string = [NSString stringWithUTF8String:path];
    if (!string) return nil;
    NSString *expanded = [string stringByExpandingTildeInPath];
    if ([[NSFileManager defaultManager] fileExistsAtPath:expanded]) {
        return [NSURL fileURLWithPath:expanded];
    }
    if (![expanded isAbsolutePath]) {
        NSURL *resource = [[NSBundle mainBundle] resourceURL];
        NSURL *bundled = [resource URLByAppendingPathComponent:expanded];
        if (bundled && [[NSFileManager defaultManager] fileExistsAtPath:[bundled path]]) return bundled;
    }
    return [NSURL fileURLWithPath:expanded];
}

#if AUDIO_SESSION
static dispatch_queue_t audio_session_queue(void);
#endif

static AVAudioPlayer *audio_new_player(NSData *data, NSError **error) {
    AVAudioPlayer *player = [[AVAudioPlayer alloc] initWithData:data error:error];
#if AUDIO_SESSION
    // -prepareToPlay calls AudioSessionSetActive on the calling thread every
    // time, live session or not, so it never runs on the caller's thread.
    if (player) dispatch_async(audio_session_queue(), ^{ [player prepareToPlay]; });
#else
    if (player) [player prepareToPlay];
#endif
    return player;
}

static void audio_release_voice(i32 index) {
    [audio_voices[index].player stop];
    AUDIO_RELEASE(audio_voices[index].player);
    audio_voices[index] = (audio_voice){0};
}

static void audio_collect_voices(void) {
    for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
        audio_voice *voice = &audio_voices[i];
        if (voice->player && voice->started && !voice->paused && ![voice->player isPlaying]) {
            audio_release_voice(i);
        }
    }
}

// Called with audio_lock held once a voice's start has run. A voice that did
// not start and is not waiting on a resume would otherwise hold its slot.
static void audio_voice_settle(AVAudioPlayer *player, ns_bool playing) {
    for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
        audio_voice *voice = &audio_voices[i];
        if (voice->player != player) continue;
        if (playing) {
            voice->started = true;
        } else if (!voice->paused) {
            audio_release_voice(i);
        }
        return;
    }
}

#if AUDIO_SESSION
static dispatch_queue_t audio_session_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("ns.audio.session", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

// The system deactivates the session on an interruption, a media-services
// reset, or when the app leaves the foreground. The session is tracked here so
// audio_player_start reactivates it on audio_session_queue before -play.
static void audio_session_watch(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
        void (^lost)(NSNotification *) = ^(NSNotification *note) {
            (void)note;
            atomic_store(&audio_session_live, false);
        };
        [center addObserverForName:AVAudioSessionInterruptionNotification object:nil queue:nil usingBlock:lost];
        [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification object:nil queue:nil usingBlock:lost];
        [center addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:nil usingBlock:lost];
    });
}

// Runs on audio_session_queue only.
static ns_bool audio_session_apply(BOOL active, char *message, size_t capacity) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    __block NSError *local = nil;
    __block BOOL ok = YES;
    if (active) {
        ok = [session setCategory:AVAudioSessionCategoryPlayback
                             mode:AVAudioSessionModeDefault
                          options:AVAudioSessionCategoryOptionMixWithOthers
                            error:&local];
    }
    if (ok) {
#if (defined(__IPHONE_27_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_0) || \
    (defined(__VISIONOS_27_0) && __VISION_OS_VERSION_MAX_ALLOWED >= __VISIONOS_27_0)
        if (@available(iOS 27.0, visionOS 27.0, *)) {
            dispatch_semaphore_t activated = dispatch_semaphore_create(0);
            void (^handler)(BOOL, NSError *) = ^(BOOL success, NSError *_Nullable err) {
                ok = success;
                local = err;
                dispatch_semaphore_signal(activated);
            };
            if (active) {
                [session activateWithOptions:AVAudioSessionActivationOptionNone completionHandler:handler];
            } else {
                [session deactivateWithOptions:AVAudioSessionDeactivationOptionNotifyOthersOnDeactivation
                             completionHandler:handler];
            }
            dispatch_semaphore_wait(activated, DISPATCH_TIME_FOREVER);
        } else
#endif
        if (active) {
            ok = [session setActive:YES error:&local];
        } else {
            ok = [session setActive:NO
                        withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                              error:&local];
        }
    }
    atomic_store(&audio_session_live, ok && active);
    if (!ok) {
        const char *utf8 = [[local localizedDescription] UTF8String];
        snprintf(message, capacity, "%s", utf8 ? utf8 : "unknown audio error");
    }
    return ok;
}

static void audio_session_wait(dispatch_semaphore_t done) {
    if ([NSThread isMainThread]) {
        while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) != 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        return;
    }
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
}

static ns_bool audio_session_set_active(BOOL active) {
    __block ns_bool ok = false;
    char message_storage[512];
    message_storage[0] = '\0';
    char *message = message_storage;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);

    audio_session_watch();
    dispatch_async(audio_session_queue(), ^{
        @autoreleasepool {
            ok = audio_session_apply(active, message, 512);
        }
        dispatch_semaphore_signal(done);
    });
    audio_session_wait(done);

    if (!ok) {
        @synchronized(audio_lock()) {
            audio_set_error([NSString stringWithUTF8String:message[0] ? message : "unknown audio error"]);
        }
        return false;
    }
    return true;
}
static ns_bool audio_session_activate_record_apply(char *message, size_t capacity) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    __block NSError *local = nil;
    __block BOOL ok = [session setCategory:AVAudioSessionCategoryPlayAndRecord
                                      mode:AVAudioSessionModeMeasurement
                                   options:AVAudioSessionCategoryOptionDefaultToSpeaker
                                     error:&local];
    if (ok) {
#if (defined(__IPHONE_27_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_0) || \
    (defined(__VISIONOS_27_0) && __VISION_OS_VERSION_MAX_ALLOWED >= __VISIONOS_27_0)
        if (@available(iOS 27.0, visionOS 27.0, *)) {
            dispatch_semaphore_t activated = dispatch_semaphore_create(0);
            void (^handler)(BOOL, NSError *) = ^(BOOL success, NSError *_Nullable err) {
                ok = success;
                local = err;
                dispatch_semaphore_signal(activated);
            };
            [session activateWithOptions:AVAudioSessionActivationOptionNone completionHandler:handler];
            dispatch_semaphore_wait(activated, DISPATCH_TIME_FOREVER);
        } else
#endif
        {
            ok = [session setActive:YES error:&local];
        }
    }
    atomic_store(&audio_session_live, ok);
    if (!ok) {
        const char *utf8 = [[local localizedDescription] UTF8String];
        snprintf(message, capacity, "%s", utf8 ? utf8 : "unknown audio error");
    }
    return ok;
}

static ns_bool audio_session_activate_record(void) {
    __block ns_bool ok = false;
    char message_storage[512];
    message_storage[0] = '\0';
    char *message = message_storage;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);

    audio_session_watch();
    dispatch_async(audio_session_queue(), ^{
        @autoreleasepool {
            ok = audio_session_activate_record_apply(message, 512);
        }
        dispatch_semaphore_signal(done);
    });
    audio_session_wait(done);

    if (!ok) {
        @synchronized(audio_lock()) {
            audio_set_error([NSString stringWithUTF8String:message[0] ? message : "unknown audio error"]);
        }
        return false;
    }
    return true;
}
#endif

// Called with audio_lock held. -play goes through the same session activation
// as -prepareToPlay on the calling thread, so every player starts on
// audio_session_queue,
// reactivating the session first when it was lost, unless its handle was
// stopped, paused, or unloaded in the meantime.
static ns_bool audio_player_start(AVAudioPlayer *player, i32 handle) {
#if AUDIO_SESSION
    audio_asset *asset = audio_asset_for_handle(handle);
    if (asset) {
        u32 serial = asset->serial;
        dispatch_async(audio_session_queue(), ^{
            @autoreleasepool {
                char message[512];
                message[0] = '\0';
                ns_bool live = atomic_load(&audio_session_live) || audio_session_apply(YES, message, sizeof(message));
                @synchronized(audio_lock()) {
                    if (!live) {
                        audio_set_error([NSString stringWithUTF8String:message[0] ? message : "unknown audio error"]);
                        audio_voice_settle(player, false);
                        return;
                    }
                    audio_asset *current = audio_asset_for_handle(handle);
                    ns_bool playing = false;
                    if (current && current->serial == serial) {
                        playing = [player play];
                        if (!playing) audio_set_error(@"audio playback could not start");
                    }
                    audio_voice_settle(player, playing);
                }
            }
        });
        return true;
    }
#endif
    (void)handle;
    ns_bool playing = [player play];
    audio_voice_settle(player, playing);
    return playing;
}

ns_bool audio_init(void) {
    @autoreleasepool {
#if AUDIO_SESSION
        if (!audio_session_set_active(YES)) return false;
#endif
        @synchronized(audio_lock()) {
            audio_clear_error();
            return true;
        }
    }
}

static AVAudioEngine *audio_rec_engine;
static AVAudioConverter *audio_rec_converter;
static AVAudioFormat *audio_rec_target_format;
static f32 *audio_rec_buffer;
static i32 audio_rec_sample_rate;
static i32 audio_rec_capacity;
static i32 audio_rec_count;
static f64 audio_rec_rms;
static ns_bool audio_rec_active;

static void audio_rec_stop_locked(void) {
    if (audio_rec_engine) {
        @try {
            [[audio_rec_engine inputNode] removeTapOnBus:0];
        } @catch (NSException *exception) {
            (void)exception;
        }
        [audio_rec_engine stop];
        AUDIO_RELEASE(audio_rec_engine);
        audio_rec_engine = nil;
    }
    if (audio_rec_converter) {
        AUDIO_RELEASE(audio_rec_converter);
        audio_rec_converter = nil;
    }
    if (audio_rec_target_format) {
        AUDIO_RELEASE(audio_rec_target_format);
        audio_rec_target_format = nil;
    }
    audio_rec_active = false;
    audio_rec_rms = 0.0;
}

void audio_shutdown(void) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_rec_stop_locked();
            if (audio_rec_buffer) {
                free(audio_rec_buffer);
                audio_rec_buffer = NULL;
            }
            audio_rec_capacity = 0;
            audio_rec_count = 0;
            audio_rec_sample_rate = 0;
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player) audio_release_voice(i);
            }
            for (i32 i = 0; i < AUDIO_MAX_ASSETS; ++i) {
                [audio_assets[i].player stop];
                AUDIO_RELEASE(audio_assets[i].player);
                AUDIO_RELEASE(audio_assets[i].data);
                audio_assets[i].player = nil;
                audio_assets[i].data = nil;
                audio_assets[i].kind = 0;
                audio_assets[i].volume = 0.0;
            }
            audio_clear_error();
        }
#if AUDIO_SESSION
        audio_session_set_active(NO);
#endif
    }
}

i32 audio_load(const char *path, i32 kind) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_clear_error();
            if (kind != AUDIO_MUSIC && kind != AUDIO_SFX) {
                audio_set_error(@"audio kind must be AUDIO_MUSIC or AUDIO_SFX");
                return 0;
            }
            NSURL *url = audio_url_for_path(path);
            if (!url || ![[NSFileManager defaultManager] fileExistsAtPath:[url path]]) {
                audio_set_error([NSString stringWithFormat:@"audio file not found: %s", path ? path : ""]);
                return 0;
            }
            NSError *error = nil;
            NSData *data = [[NSData alloc] initWithContentsOfURL:url
                                                        options:NSDataReadingMappedIfSafe
                                                          error:&error];
            if (!data) {
                audio_set_error([error localizedDescription]);
                return 0;
            }
            AVAudioPlayer *probe = audio_new_player(data, &error);
            if (!probe) {
                AUDIO_RELEASE(data);
                audio_set_error([error localizedDescription]);
                return 0;
            }
            i32 index = -1;
            for (i32 i = 0; i < AUDIO_MAX_ASSETS; ++i) {
                if (!audio_assets[i].data) {
                    index = i;
                    break;
                }
            }
            if (index < 0) {
                AUDIO_RELEASE(probe);
                AUDIO_RELEASE(data);
                audio_set_error(@"audio asset limit reached");
                return 0;
            }
            audio_asset *asset = &audio_assets[index];
            asset->generation = (asset->generation + 1) & 0x7fffff;
            if (asset->generation == 0) asset->generation = 1;
            asset->data = data;
            asset->kind = kind;
            asset->volume = 1.0;
#if AUDIO_SESSION
            asset->volume_pending = false;
#endif
            if (kind == AUDIO_MUSIC) {
                asset->player = probe;
                [asset->player setVolume:(float)audio_master_volume];
            } else {
                asset->player = nil;
                AUDIO_RELEASE(probe);
            }
            return audio_make_handle(index, asset->generation);
        }
    }
}

i32 audio_load_music(const char *path) {
    return audio_load(path, AUDIO_MUSIC);
}

i32 audio_load_sfx(const char *path) {
    return audio_load(path, AUDIO_SFX);
}

void audio_unload(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return;
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) audio_release_voice(i);
            }
            [asset->player stop];
            AUDIO_RELEASE(asset->player);
            AUDIO_RELEASE(asset->data);
            asset->player = nil;
            asset->data = nil;
            asset->kind = 0;
            asset->volume = 0.0;
            audio_clear_error();
        }
    }
}

ns_bool audio_play(i32 handle, ns_bool loop) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_clear_error();
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) {
                audio_set_error(@"invalid audio handle");
                return false;
            }
            if (asset->kind == AUDIO_MUSIC) {
                asset->serial++;
                [asset->player stop];
                [asset->player setCurrentTime:0.0];
                [asset->player setNumberOfLoops:loop ? -1 : 0];
                if (!audio_player_start(asset->player, handle)) {
                    audio_set_error(@"audio playback could not start");
                    return false;
                }
                return true;
            }
            audio_collect_voices();
            i32 voice_index = -1;
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (!audio_voices[i].player) {
                    voice_index = i;
                    break;
                }
            }
            if (voice_index < 0) {
                audio_set_error(@"simultaneous audio voice limit reached");
                return false;
            }
            NSError *error = nil;
            AVAudioPlayer *player = audio_new_player(asset->data, &error);
            if (!player) {
                audio_set_error([error localizedDescription]);
                return false;
            }
            [player setNumberOfLoops:loop ? -1 : 0];
            [player setVolume:(float)(asset->volume * audio_master_volume)];
            audio_voices[voice_index] = (audio_voice){.player = player, .handle = handle};
            if (!audio_player_start(player, handle)) {
                audio_release_voice(voice_index);
                audio_set_error(@"audio playback could not start");
                return false;
            }
            return true;
        }
    }
}

void audio_pause(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return;
            asset->serial++;
            if (asset->kind == AUDIO_MUSIC) [asset->player pause];
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) {
                    [audio_voices[i].player pause];
                    audio_voices[i].paused = true;
                }
            }
            audio_clear_error();
        }
    }
}

ns_bool audio_resume(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_clear_error();
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) {
                audio_set_error(@"invalid audio handle");
                return false;
            }
            ns_bool resumed = false;
            if (asset->kind == AUDIO_MUSIC) {
                if (!audio_player_start(asset->player, handle)) {
                    audio_set_error(@"audio playback could not resume");
                    return false;
                }
                return true;
            }
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) {
                    audio_voices[i].started = false;
                    audio_voices[i].paused = false;
                    resumed = audio_player_start(audio_voices[i].player, handle) || resumed;
                }
            }
            return resumed;
        }
    }
}

void audio_stop(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return;
            asset->serial++;
            if (asset->kind == AUDIO_MUSIC) {
                [asset->player stop];
                [asset->player setCurrentTime:0.0];
            }
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) audio_release_voice(i);
            }
            audio_clear_error();
        }
    }
}

void audio_stop_all(void) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            for (i32 i = 0; i < AUDIO_MAX_ASSETS; ++i) {
                audio_assets[i].serial++;
                if (audio_assets[i].player) {
                    [audio_assets[i].player stop];
                    [audio_assets[i].player setCurrentTime:0.0];
                }
            }
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player) audio_release_voice(i);
            }
            audio_clear_error();
        }
    }
}

// Called under audio_lock. AVAudioPlayer can block while refilling its
// decoder. Coalesce gain changes on the playback queue and release our
// lock before calling the player so a fade never stalls the render loop.
static void audio_update_music_volume(audio_asset *asset) {
    AVAudioPlayer *player = asset->player;
    if (!player) return;
#if AUDIO_SESSION
    if (asset->volume_pending) return;
    asset->volume_pending = true;
    dispatch_async(audio_session_queue(), ^{
        float level;
        @synchronized(audio_lock()) {
            // Slots can be unloaded and reused while an update is queued.
            if (asset->player != player) return;
            asset->volume_pending = false;
            level = (float)(asset->volume * audio_master_volume);
        }
        [player setVolume:level];
    });
#else
    [player setVolume:(float)(asset->volume * audio_master_volume)];
#endif
}

void audio_set_volume(i32 handle, f64 volume) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return;
            asset->volume = audio_clamp_volume(volume);
            audio_update_music_volume(asset);
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) {
                    [audio_voices[i].player setVolume:(float)(asset->volume * audio_master_volume)];
                }
            }
            audio_clear_error();
        }
    }
}

void audio_set_master_volume(f64 volume) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_master_volume = audio_clamp_volume(volume);
            for (i32 i = 0; i < AUDIO_MAX_ASSETS; ++i) {
                audio_asset *asset = &audio_assets[i];
                audio_update_music_volume(asset);
            }
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                audio_asset *asset = audio_asset_for_handle(audio_voices[i].handle);
                if (audio_voices[i].player && asset) {
                    [audio_voices[i].player setVolume:(float)(asset->volume * audio_master_volume)];
                }
            }
            audio_clear_error();
        }
    }
}

ns_bool audio_is_playing(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return false;
            if (asset->player && [asset->player isPlaying]) return true;
            audio_collect_voices();
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].handle == handle && [audio_voices[i].player isPlaying]) return true;
            }
            return false;
        }
    }
}

f64 audio_duration(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return 0.0;
            if (asset->player) return [asset->player duration];
            NSError *error = nil;
            AVAudioPlayer *player = audio_new_player(asset->data, &error);
            if (!player) return 0.0;
            f64 duration = [player duration];
            AUDIO_RELEASE(player);
            return duration;
        }
    }
}

f64 audio_position(i32 handle) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) return 0.0;
            if (asset->player) return [asset->player currentTime];
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                if (audio_voices[i].player && audio_voices[i].handle == handle) {
                    return [audio_voices[i].player currentTime];
                }
            }
            return 0.0;
        }
    }
}

ns_bool audio_seek(i32 handle, f64 seconds) {
    @autoreleasepool {
        @synchronized(audio_lock()) {
            audio_clear_error();
            audio_asset *asset = audio_asset_for_handle(handle);
            if (!asset) {
                audio_set_error(@"invalid audio handle");
                return false;
            }
            ns_bool found = false;
            if (asset->player) {
                f64 duration = [asset->player duration];
                [asset->player setCurrentTime:seconds < 0.0 ? 0.0 : (seconds > duration ? duration : seconds)];
                found = true;
            }
            for (i32 i = 0; i < AUDIO_MAX_VOICES; ++i) {
                AVAudioPlayer *player = audio_voices[i].player;
                if (player && audio_voices[i].handle == handle) {
                    f64 duration = [player duration];
                    [player setCurrentTime:seconds < 0.0 ? 0.0 : (seconds > duration ? duration : seconds)];
                    found = true;
                }
            }
            return found;
        }
    }
}

const char *audio_last_error(void) {
    return audio_error;
}

void audio_speak(const char *text, const char *lang, f64 rate) {
    @autoreleasepool {
        static AVSpeechSynthesizer *voice;
        if (!voice) voice = [[AVSpeechSynthesizer alloc] init];
        [voice stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        if (!text || !text[0]) return;
        NSString *str = [NSString stringWithUTF8String:text];
        if (!str || !str.length) return;
        NSString *language = (lang && lang[0]) ? [NSString stringWithUTF8String:lang] : @"en-US";
        AVSpeechUtterance *utterance = [AVSpeechUtterance speechUtteranceWithString:str];
        utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:language ?: @"en-US"];
        f64 clamped = rate <= 0.0 ? 0.43 : (rate < 0.1 ? 0.1 : (rate > 1.0 ? 1.0 : rate));
        utterance.rate = (float)clamped;
        [voice speakUtterance:utterance];
    }
}

static void audio_rec_put_u16(unsigned char *p, u32 v) {
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void audio_rec_put_u32(unsigned char *p, u32 v) {
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void audio_rec_append_samples(const f32 *samples, i32 frames) {
    if (!samples || frames <= 0) return;
    @synchronized(audio_lock()) {
        if (!audio_rec_active || !audio_rec_buffer || audio_rec_capacity <= 0) return;
        i32 avail = audio_rec_capacity - audio_rec_count;
        i32 take = frames < avail ? frames : avail;
        if (take > 0) {
            memcpy(audio_rec_buffer + audio_rec_count, samples, (size_t)take * sizeof(f32));
            audio_rec_count += take;
        }
        f64 sum_sq = 0.0;
        for (i32 i = 0; i < frames; ++i) {
            f64 v = (f64)samples[i];
            sum_sq += v * v;
        }
        f64 rms = sqrt(sum_sq / (f64)frames);
        if (rms > 1.0) rms = 1.0;
        audio_rec_rms = audio_rec_rms * 0.45 + rms * 0.55;
    }
}

ns_bool audio_rec_start(i32 sample_rate, i32 max_seconds) {
    @autoreleasepool {
        if (sample_rate <= 0) sample_rate = 16000;
        if (max_seconds <= 0) max_seconds = 30;
        if (max_seconds > 300) max_seconds = 300;
        i64 cap64 = (i64)sample_rate * (i64)max_seconds;
        if (cap64 <= 0 || cap64 > 16000000) {
            audio_set_error(@"invalid recording buffer size");
            return false;
        }
        @synchronized(audio_lock()) {
            audio_clear_error();
            audio_rec_stop_locked();
            i32 cap = (i32)cap64;
            if (cap != audio_rec_capacity || !audio_rec_buffer) {
                f32 *nb = (f32 *)realloc(audio_rec_buffer, (size_t)cap * sizeof(f32));
                if (!nb) {
                    audio_set_error(@"failed to allocate recording buffer");
                    return false;
                }
                audio_rec_buffer = nb;
                audio_rec_capacity = cap;
            }
            audio_rec_sample_rate = sample_rate;
            audio_rec_count = 0;
            audio_rec_rms = 0.0;
        }
#if AUDIO_SESSION
        if (!audio_session_activate_record()) {
            return false;
        }
#endif
        @synchronized(audio_lock()) {
            AVAudioEngine *engine = [[AVAudioEngine alloc] init];
            AVAudioInputNode *input = [engine inputNode];
            AVAudioFormat *in_fmt = [input outputFormatForBus:0];
            if (!in_fmt || [in_fmt sampleRate] <= 0.0 || [in_fmt channelCount] == 0) {
                AUDIO_RELEASE(engine);
                audio_set_error(@"no audio input device available");
                return false;
            }
            AVAudioFormat *out_fmt = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                                      sampleRate:(double)sample_rate
                                                                        channels:1
                                                                     interleaved:NO];
            AVAudioConverter *conv = [[AVAudioConverter alloc] initFromFormat:in_fmt toFormat:out_fmt];
            if (!conv) {
                AUDIO_RELEASE(out_fmt);
                AUDIO_RELEASE(engine);
                audio_set_error(@"failed to create audio input converter");
                return false;
            }
            audio_rec_engine = engine;
            audio_rec_target_format = out_fmt;
            audio_rec_converter = conv;
            audio_rec_active = true;

            double ratio = (double)sample_rate / [in_fmt sampleRate];
            AVAudioNodeTapBlock tap_block = ^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
                (void)when;
                if (!buffer || buffer.frameLength == 0) return;
                AVAudioFrameCount out_cap = (AVAudioFrameCount)((double)buffer.frameLength * ratio + 32.0);
                if (out_cap < 64) out_cap = 64;
                AVAudioPCMBuffer *converted = [[AVAudioPCMBuffer alloc] initWithPCMFormat:out_fmt frameCapacity:out_cap];
                if (!converted) return;
                __block BOOL fed = NO;
                NSError *conv_err = nil;
                AVAudioConverterOutputStatus status = [conv convertToBuffer:converted
                                                                      error:&conv_err
                                                         withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount in_packets, AVAudioConverterInputStatus *out_status) {
                    (void)in_packets;
                    if (fed) {
                        *out_status = AVAudioConverterInputStatus_NoDataNow;
                        return nil;
                    }
                    fed = YES;
                    *out_status = AVAudioConverterInputStatus_HaveData;
                    return buffer;
                }];
                if ((status == AVAudioConverterOutputStatus_HaveData ||
                     status == AVAudioConverterOutputStatus_InputRanDry) &&
                    converted.frameLength > 0 && converted.floatChannelData && converted.floatChannelData[0]) {
                    audio_rec_append_samples(converted.floatChannelData[0], (i32)converted.frameLength);
                }
                AUDIO_RELEASE(converted);
            };
#if (defined(__MAC_27_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_27_0) || \
    (defined(__IPHONE_27_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_0) || \
    (defined(__VISIONOS_27_0) && __VISION_OS_VERSION_MAX_ALLOWED >= __VISIONOS_27_0)
            if (@available(macOS 27.0, iOS 27.0, visionOS 27.0, *)) {
                NSError *tap_err = nil;
                if (![input installTapOnBus:0 bufferSize:1024 format:in_fmt error:&tap_err block:tap_block]) {
                    audio_rec_stop_locked();
                    audio_set_error(tap_err ? tap_err.localizedDescription : @"failed to install audio input tap");
                    return false;
                }
            } else
#endif
            {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                [input installTapOnBus:0 bufferSize:1024 format:in_fmt block:tap_block];
#pragma clang diagnostic pop
            }

            NSError *start_err = nil;
            [engine prepare];
            if (![engine startAndReturnError:&start_err]) {
                audio_rec_stop_locked();
                audio_set_error(start_err ? start_err.localizedDescription : @"failed to start audio recording engine");
                return false;
            }
            return true;
        }
    }
}

i32 audio_rec_stop(void) {
    @autoreleasepool {
        i32 captured = 0;
        @synchronized(audio_lock()) {
            audio_rec_stop_locked();
            captured = audio_rec_count;
            audio_clear_error();
        }
        return captured;
    }
}

ns_bool audio_rec_is_recording(void) {
    @synchronized(audio_lock()) {
        return audio_rec_active;
    }
}

f64 audio_rec_level(void) {
    @synchronized(audio_lock()) {
        return audio_rec_active ? audio_rec_rms : 0.0;
    }
}

f64 audio_rec_duration(void) {
    @synchronized(audio_lock()) {
        if (audio_rec_sample_rate <= 0) return 0.0;
        return (f64)audio_rec_count / (f64)audio_rec_sample_rate;
    }
}

i32 audio_rec_read(f32 *out, i32 max_samples) {
    if (!out || max_samples <= 0) return 0;
    @synchronized(audio_lock()) {
        if (!audio_rec_buffer || audio_rec_count <= 0) return 0;
        i32 take = audio_rec_count < max_samples ? audio_rec_count : max_samples;
        memcpy(out, audio_rec_buffer, (size_t)take * sizeof(f32));
        return take;
    }
}

ns_bool audio_rec_save_wav(const char *path) {
    @autoreleasepool {
        if (!path || !path[0]) return false;
        f32 *copy = NULL;
        i32 count = 0;
        i32 sr = 16000;
        @synchronized(audio_lock()) {
            audio_clear_error();
            if (!audio_rec_buffer || audio_rec_count <= 0) {
                audio_set_error(@"no recorded audio to save");
                return false;
            }
            count = audio_rec_count;
            sr = audio_rec_sample_rate > 0 ? audio_rec_sample_rate : 16000;
            copy = (f32 *)malloc((size_t)count * sizeof(f32));
            if (!copy) {
                audio_set_error(@"out of memory saving wav");
                return false;
            }
            memcpy(copy, audio_rec_buffer, (size_t)count * sizeof(f32));
        }
        u32 data_bytes = (u32)count * 2u;
        u32 total_bytes = 44u + data_bytes;
        unsigned char *wav = (unsigned char *)malloc(total_bytes);
        if (!wav) {
            free(copy);
            return false;
        }
        memcpy(wav, "RIFF", 4);
        audio_rec_put_u32(wav + 4, 36u + data_bytes);
        memcpy(wav + 8, "WAVE", 4);
        memcpy(wav + 12, "fmt ", 4);
        audio_rec_put_u32(wav + 16, 16u);
        audio_rec_put_u16(wav + 20, 1u);
        audio_rec_put_u16(wav + 22, 1u);
        audio_rec_put_u32(wav + 24, (u32)sr);
        audio_rec_put_u32(wav + 28, (u32)sr * 2u);
        audio_rec_put_u16(wav + 32, 2u);
        audio_rec_put_u16(wav + 34, 16u);
        memcpy(wav + 36, "data", 4);
        audio_rec_put_u32(wav + 40, data_bytes);
        unsigned char *dst = wav + 44;
        for (i32 i = 0; i < count; ++i) {
            f32 s = copy[i];
            if (s > 1.0f) s = 1.0f;
            if (s < -1.0f) s = -1.0f;
            i32 v = (i32)(s * 32767.0f);
            audio_rec_put_u16(dst + (size_t)i * 2u, (u32)(v & 0xffff));
        }
        free(copy);
        NSString *ns_path = [[NSString stringWithUTF8String:path] stringByExpandingTildeInPath];
        NSData *data = [NSData dataWithBytesNoCopy:wav length:total_bytes freeWhenDone:YES];
        NSError *err = nil;
        BOOL ok = [data writeToFile:ns_path options:NSDataWritingAtomic error:&err];
        if (!ok) {
            @synchronized(audio_lock()) {
                audio_set_error(err ? err.localizedDescription : @"failed to write wav file");
            }
            return false;
        }
        return true;
    }
}
