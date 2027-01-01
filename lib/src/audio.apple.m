#include "audio.h"

#include <TargetConditionals.h>
#import <AVFAudio/AVFAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#if TARGET_OS_OSX
#import <CoreAudio/CoreAudio.h>
#endif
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
static atomic_bool audio_mic_keep_session;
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
        [center addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:nil usingBlock:^(NSNotification *note) {
            (void)note;
            if (!atomic_load(&audio_mic_keep_session)) {
                atomic_store(&audio_session_live, false);
            }
        }];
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

// ===========================================================================
// Low-latency live microphone capture (AudioUnit + lock-free SPSC ring)
// ===========================================================================

#define AUDIO_MIC_RING_CAP 16384u
#define AUDIO_MIC_RING_MASK (AUDIO_MIC_RING_CAP - 1u)
#define AUDIO_MIC_SCRATCH_CAP 4096

static AudioComponentInstance audio_mic_unit = NULL;
static AudioConverterRef audio_mic_converter = NULL;
static f32 audio_mic_ring[AUDIO_MIC_RING_CAP];
static _Atomic u32 audio_mic_wr;
static _Atomic u32 audio_mic_rd;
static _Atomic i32 audio_mic_overruns_count;
static _Atomic i32 audio_mic_active;
// Odd generations skip input. The reader waits for the producer to discard
// the previous generation, including any callback in flight at standby.
static _Atomic u32 audio_mic_generation;
static _Atomic u32 audio_mic_published_generation;
static _Atomic i32 audio_mic_wait_frames;
static _Atomic i32 audio_mic_sem_pending;
static dispatch_semaphore_t audio_mic_sem = NULL;

static f32 *audio_mic_in_buf = NULL;
static f32 *audio_mic_out_buf = NULL;
static i32 audio_mic_buf_cap = 0;
static i32 audio_mic_sr = 48000;
static i32 audio_mic_hw_sr = 48000;
static i32 audio_mic_req_frames = 240;
static char audio_mic_dev_name[256];
static AudioBufferList *audio_mic_in_abl = NULL;
static BOOL audio_mic_conv_fed = NO;
static f32 *audio_mic_conv_src = NULL;
static UInt32 audio_mic_conv_src_frames = 0;

static void audio_mic_ring_push(const f32 *samples, i32 count) {
    if (!samples || count <= 0) return;
    u32 wr = atomic_load_explicit(&audio_mic_wr, memory_order_relaxed);
    u32 rd = atomic_load_explicit(&audio_mic_rd, memory_order_acquire);
    u32 free_slots = AUDIO_MIC_RING_CAP - (wr - rd);
    if ((u32)count > free_slots) {
        atomic_fetch_add_explicit(&audio_mic_overruns_count, 1, memory_order_relaxed);
        u32 drop = (u32)count - free_slots;
        if (drop > AUDIO_MIC_RING_CAP) drop = AUDIO_MIC_RING_CAP;
        rd += drop;
        atomic_store_explicit(&audio_mic_rd, rd, memory_order_release);
        if (count > (i32)AUDIO_MIC_RING_CAP) {
            samples += (count - (i32)AUDIO_MIC_RING_CAP);
            count = (i32)AUDIO_MIC_RING_CAP;
        }
    }
    u32 idx = wr & AUDIO_MIC_RING_MASK;
    u32 first = AUDIO_MIC_RING_CAP - idx;
    if ((u32)count <= first) {
        memcpy(audio_mic_ring + idx, samples, (size_t)count * sizeof(f32));
    } else {
        memcpy(audio_mic_ring + idx, samples, (size_t)first * sizeof(f32));
        memcpy(audio_mic_ring, samples + first, (size_t)(count - (i32)first) * sizeof(f32));
    }
    wr += (u32)count;
    atomic_store_explicit(&audio_mic_wr, wr, memory_order_release);
    i32 need = atomic_load_explicit(&audio_mic_wait_frames, memory_order_relaxed);
    if (need > 0 && (i32)(wr - rd) >= need && audio_mic_sem) {
        i32 expected = 0;
        if (atomic_compare_exchange_strong_explicit(&audio_mic_sem_pending, &expected, 1,
                                                    memory_order_release, memory_order_relaxed)) {
            dispatch_semaphore_signal(audio_mic_sem);
        }
    }
}

static OSStatus audio_mic_conv_cb(AudioConverterRef converter, UInt32 *io_packets, AudioBufferList *io_data,
                                  AudioStreamPacketDescription **out_desc, void *user_data) {
    (void)converter;
    (void)out_desc;
    (void)user_data;
    if (audio_mic_conv_fed || !audio_mic_conv_src || audio_mic_conv_src_frames == 0) {
        *io_packets = 0;
        io_data->mNumberBuffers = 1;
        io_data->mBuffers[0].mData = NULL;
        io_data->mBuffers[0].mDataByteSize = 0;
        io_data->mBuffers[0].mNumberChannels = 1;
        return 0;
    }
    audio_mic_conv_fed = YES;
    *io_packets = audio_mic_conv_src_frames;
    io_data->mNumberBuffers = 1;
    io_data->mBuffers[0].mNumberChannels = 1;
    io_data->mBuffers[0].mDataByteSize = audio_mic_conv_src_frames * sizeof(f32);
    io_data->mBuffers[0].mData = audio_mic_conv_src;
    return 0;
}

static OSStatus audio_mic_input_cb(void *in_ref_con, AudioUnitRenderActionFlags *io_flags,
                                   const AudioTimeStamp *in_time_stamp, UInt32 in_bus_number,
                                   UInt32 in_number_frames, AudioBufferList *io_data) {
    (void)in_ref_con;
    (void)io_data;
    if (!atomic_load_explicit(&audio_mic_active, memory_order_acquire)) return noErr;
    u32 generation = atomic_load_explicit(&audio_mic_generation, memory_order_acquire);
    if (generation & 1u) return noErr;
    if (generation != atomic_load_explicit(&audio_mic_published_generation, memory_order_relaxed)) {
        atomic_store_explicit(&audio_mic_rd, atomic_load_explicit(&audio_mic_wr, memory_order_relaxed),
                              memory_order_relaxed);
        atomic_store_explicit(&audio_mic_published_generation, generation, memory_order_release);
    }
    if (!audio_mic_unit || !audio_mic_in_buf || !audio_mic_in_abl) return noErr;
    UInt32 frames = in_number_frames;
    if (frames > (UInt32)audio_mic_buf_cap) frames = (UInt32)audio_mic_buf_cap;
    audio_mic_in_abl->mNumberBuffers = 1;
    audio_mic_in_abl->mBuffers[0].mNumberChannels = 1;
    audio_mic_in_abl->mBuffers[0].mDataByteSize = frames * sizeof(f32);
    audio_mic_in_abl->mBuffers[0].mData = audio_mic_in_buf;
    OSStatus status = AudioUnitRender(audio_mic_unit, io_flags, in_time_stamp, in_bus_number, frames, audio_mic_in_abl);
    if (status != noErr) return status;

    if (audio_mic_converter && audio_mic_out_buf) {
        audio_mic_conv_fed = NO;
        audio_mic_conv_src = audio_mic_in_buf;
        audio_mic_conv_src_frames = frames;
        UInt32 out_packets = (UInt32)audio_mic_buf_cap;
        AudioBufferList out_abl;
        out_abl.mNumberBuffers = 1;
        out_abl.mBuffers[0].mNumberChannels = 1;
        out_abl.mBuffers[0].mDataByteSize = out_packets * sizeof(f32);
        out_abl.mBuffers[0].mData = audio_mic_out_buf;
        OSStatus cst = AudioConverterFillComplexBuffer(audio_mic_converter, audio_mic_conv_cb, NULL,
                                                       &out_packets, &out_abl, NULL);
        if ((cst == noErr || cst == 0) && out_packets > 0) {
            audio_mic_ring_push(audio_mic_out_buf, (i32)out_packets);
        }
    } else {
        audio_mic_ring_push(audio_mic_in_buf, (i32)frames);
    }
    return noErr;
}

static void audio_mic_teardown_unit_locked(void) {
    atomic_store_explicit(&audio_mic_active, 0, memory_order_release);
    if (audio_mic_unit) {
        AudioOutputUnitStop(audio_mic_unit);
        AudioUnitUninitialize(audio_mic_unit);
        AudioComponentInstanceDispose(audio_mic_unit);
        audio_mic_unit = NULL;
    }
    if (audio_mic_converter) {
        AudioConverterDispose(audio_mic_converter);
        audio_mic_converter = NULL;
    }
    if (audio_mic_in_buf) {
        free(audio_mic_in_buf);
        audio_mic_in_buf = NULL;
    }
    if (audio_mic_out_buf) {
        free(audio_mic_out_buf);
        audio_mic_out_buf = NULL;
    }
    if (audio_mic_in_abl) {
        free(audio_mic_in_abl);
        audio_mic_in_abl = NULL;
    }
    audio_mic_buf_cap = 0;
}

#if TARGET_OS_OSX
static const AudioObjectPropertyElement NS_AUDIO_ELEMENT_MAIN = 0;

static bool audio_osx_device_is_vmic(AudioObjectID dev) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyDeviceUID,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    CFStringRef uid = NULL;
    UInt32 size = sizeof(uid);
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &uid) != noErr || !uid) return false;
    bool match = CFStringCompare(uid, CFSTR("com.ns.mic.device"), 0) == kCFCompareEqualTo;
    CFRelease(uid);
    return match;
}

static bool audio_osx_device_has_input(AudioObjectID dev) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeInput,
        NS_AUDIO_ELEMENT_MAIN
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) != noErr || size == 0) return false;
    AudioBufferList *abl = (AudioBufferList *)malloc(size);
    if (!abl) return false;
    bool has_ch = false;
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, abl) == noErr) {
        for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
            if (abl->mBuffers[i].mNumberChannels > 0) { has_ch = true; break; }
        }
    }
    free(abl);
    return has_ch;
}

static void audio_osx_copy_device_name(AudioObjectID dev, char *out, size_t cap) {
    out[0] = '\0';
    AudioObjectPropertyAddress addr = {
        kAudioObjectPropertyName,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    CFStringRef name = NULL;
    UInt32 size = sizeof(name);
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &name) == noErr && name) {
        CFStringGetCString(name, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(name);
    }
}

static AudioObjectID audio_osx_pick_input_device(void) {
    AudioObjectPropertyAddress def_addr = {
        kAudioHardwarePropertyDefaultInputDevice,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &def_addr, 0, NULL, &size, &dev) == noErr &&
        dev != kAudioObjectUnknown && !audio_osx_device_is_vmic(dev) && audio_osx_device_has_input(dev)) {
        return dev;
    }
    AudioObjectPropertyAddress list_addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list_addr, 0, NULL, &size) != noErr || size == 0) {
        return kAudioObjectUnknown;
    }
    UInt32 count = size / sizeof(AudioObjectID);
    AudioObjectID *devs = (AudioObjectID *)malloc(size);
    if (!devs) return kAudioObjectUnknown;
    AudioObjectID picked = kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &list_addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            if (!audio_osx_device_is_vmic(devs[i]) && audio_osx_device_has_input(devs[i])) {
                picked = devs[i];
                break;
            }
        }
    }
    free(devs);
    return picked;
}
#endif

static ns_bool audio_mic_configure_and_start_locked(i32 sample_rate, i32 buffer_frames) {
    audio_mic_teardown_unit_locked();
    if (!audio_mic_sem) audio_mic_sem = dispatch_semaphore_create(0);
    atomic_store_explicit(&audio_mic_wr, 0, memory_order_relaxed);
    atomic_store_explicit(&audio_mic_rd, 0, memory_order_relaxed);
    atomic_store_explicit(&audio_mic_overruns_count, 0, memory_order_relaxed);
    atomic_store_explicit(&audio_mic_sem_pending, 0, memory_order_relaxed);
    atomic_store_explicit(&audio_mic_wait_frames, buffer_frames, memory_order_relaxed);

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
#if AUDIO_SESSION
    desc.componentSubType = kAudioUnitSubType_RemoteIO;
#else
    desc.componentSubType = kAudioUnitSubType_HALOutput;
#endif
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        audio_set_error(@"audio input component not found");
        return false;
    }
    AudioComponentInstance unit = NULL;
    OSStatus st = AudioComponentInstanceNew(comp, &unit);
    if (st != noErr || !unit) {
        audio_set_error([NSString stringWithFormat:@"AudioComponentInstanceNew failed: %d", (int)st]);
        return false;
    }

    UInt32 enable_in = 1;
    UInt32 disable_out = 0;
    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &enable_in, sizeof(enable_in));
    if (st != noErr) {
        AudioComponentInstanceDispose(unit);
        audio_set_error([NSString stringWithFormat:@"EnableIO input failed: %d", (int)st]);
        return false;
    }
    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &disable_out, sizeof(disable_out));
    if (st != noErr) {
        AudioComponentInstanceDispose(unit);
        audio_set_error([NSString stringWithFormat:@"DisableIO output failed: %d", (int)st]);
        return false;
    }

    f64 hw_rate = (f64)sample_rate;
#if TARGET_OS_OSX
    AudioObjectID dev = audio_osx_pick_input_device();
    if (dev == kAudioObjectUnknown) {
        AudioComponentInstanceDispose(unit);
        audio_set_error(@"no physical audio input device available");
        return false;
    }
    audio_osx_copy_device_name(dev, audio_mic_dev_name, sizeof(audio_mic_dev_name));
    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof(dev));
    if (st != noErr) {
        AudioComponentInstanceDispose(unit);
        audio_set_error([NSString stringWithFormat:@"Set CurrentDevice failed: %d", (int)st]);
        return false;
    }
    UInt32 buf_sz = (UInt32)buffer_frames;
    AudioObjectPropertyAddress bsz_addr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeInput,
        NS_AUDIO_ELEMENT_MAIN
    };
    AudioObjectSetPropertyData(dev, &bsz_addr, 0, NULL, sizeof(buf_sz), &buf_sz);

    AudioStreamBasicDescription hw_asbd;
    memset(&hw_asbd, 0, sizeof(hw_asbd));
    UInt32 hw_size = sizeof(hw_asbd);
    if (AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 1, &hw_asbd, &hw_size) == noErr &&
        hw_asbd.mSampleRate > 0.0) {
        hw_rate = hw_asbd.mSampleRate;
    }
#else
    double session_sr = [[AVAudioSession sharedInstance] sampleRate];
    if (session_sr > 0.0) hw_rate = session_sr;
    snprintf(audio_mic_dev_name, sizeof(audio_mic_dev_name), "iPhone Microphone");
#endif

    audio_mic_hw_sr = (i32)(hw_rate + 0.5);
    audio_mic_sr = sample_rate;
    audio_mic_req_frames = buffer_frames;

    AudioStreamBasicDescription in_fmt;
    memset(&in_fmt, 0, sizeof(in_fmt));
    in_fmt.mSampleRate = hw_rate;
    in_fmt.mFormatID = kAudioFormatLinearPCM;
    in_fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    in_fmt.mFramesPerPacket = 1;
    in_fmt.mChannelsPerFrame = 1;
    in_fmt.mBitsPerChannel = 32;
    in_fmt.mBytesPerFrame = sizeof(f32);
    in_fmt.mBytesPerPacket = sizeof(f32);

    st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &in_fmt, sizeof(in_fmt));
    if (st != noErr) {
        AudioComponentInstanceDispose(unit);
        audio_set_error([NSString stringWithFormat:@"Set StreamFormat failed: %d", (int)st]);
        return false;
    }

    if (fabs(hw_rate - (f64)sample_rate) > 1.0) {
        AudioStreamBasicDescription out_fmt = in_fmt;
        out_fmt.mSampleRate = (f64)sample_rate;
        AudioConverterRef conv = NULL;
        OSStatus cst = AudioConverterNew(&in_fmt, &out_fmt, &conv);
        if (cst != noErr || !conv) {
            AudioComponentInstanceDispose(unit);
            audio_set_error([NSString stringWithFormat:@"AudioConverterNew failed: %d", (int)cst]);
            return false;
        }
        audio_mic_converter = conv;
    }

    UInt32 max_frames = AUDIO_MIC_SCRATCH_CAP;
    AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));

    audio_mic_in_buf = (f32 *)calloc(AUDIO_MIC_SCRATCH_CAP, sizeof(f32));
    audio_mic_out_buf = (f32 *)calloc(AUDIO_MIC_SCRATCH_CAP, sizeof(f32));
    audio_mic_in_abl = (AudioBufferList *)calloc(1, sizeof(AudioBufferList));
    if (!audio_mic_in_buf || !audio_mic_out_buf || !audio_mic_in_abl) {
        audio_mic_unit = unit;
        audio_mic_teardown_unit_locked();
        audio_set_error(@"out of memory allocating mic buffers");
        return false;
    }
    audio_mic_buf_cap = AUDIO_MIC_SCRATCH_CAP;

    AURenderCallbackStruct cb;
    cb.inputProc = audio_mic_input_cb;
    cb.inputProcRefCon = NULL;
    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cb, sizeof(cb));
    if (st != noErr) {
        audio_mic_unit = unit;
        audio_mic_teardown_unit_locked();
        audio_set_error([NSString stringWithFormat:@"SetInputCallback failed: %d", (int)st]);
        return false;
    }

    st = AudioUnitInitialize(unit);
    if (st != noErr) {
        audio_mic_unit = unit;
        audio_mic_teardown_unit_locked();
        audio_set_error([NSString stringWithFormat:@"AudioUnitInitialize failed: %d", (int)st]);
        return false;
    }

    audio_mic_unit = unit;
    atomic_store_explicit(&audio_mic_active, 1, memory_order_release);
    st = AudioOutputUnitStart(unit);
    if (st != noErr) {
        audio_mic_teardown_unit_locked();
        audio_set_error([NSString stringWithFormat:@"AudioOutputUnitStart failed: %d", (int)st]);
        return false;
    }
    return true;
}

#if AUDIO_SESSION
static void audio_mic_install_ios_observers(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
        [center addObserverForName:AVAudioSessionInterruptionNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
            if (!atomic_load(&audio_mic_keep_session)) return;
            NSNumber *type_num = note.userInfo[AVAudioSessionInterruptionTypeKey];
            if (!type_num) return;
            AVAudioSessionInterruptionType type = (AVAudioSessionInterruptionType)[type_num unsignedIntegerValue];
            if (type == AVAudioSessionInterruptionTypeBegan) {
                @synchronized(audio_lock()) {
                    if (audio_mic_unit) {
                        atomic_store_explicit(&audio_mic_active, 0, memory_order_release);
                        AudioOutputUnitStop(audio_mic_unit);
                    }
                }
            } else if (type == AVAudioSessionInterruptionTypeEnded) {
                dispatch_async(audio_session_queue(), ^{
                    if (!atomic_load(&audio_mic_keep_session)) return;
                    AVAudioSession *session = [AVAudioSession sharedInstance];
                    NSError *err = nil;
                    [session setActive:YES error:&err];
                    @synchronized(audio_lock()) {
                        if (atomic_load(&audio_mic_keep_session) && audio_mic_unit) {
                            atomic_store_explicit(&audio_mic_active, 1, memory_order_release);
                            AudioOutputUnitStart(audio_mic_unit);
                        }
                    }
                });
            }
        }];
        [center addObserverForName:AVAudioSessionRouteChangeNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
            (void)note;
            if (!atomic_load(&audio_mic_keep_session)) return;
            dispatch_async(audio_session_queue(), ^{
                @synchronized(audio_lock()) {
                    if (atomic_load(&audio_mic_keep_session)) {
                        audio_mic_configure_and_start_locked(audio_mic_sr, audio_mic_req_frames);
                    }
                }
            });
        }];
        [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
            (void)note;
            if (!atomic_load(&audio_mic_keep_session)) return;
            dispatch_async(audio_session_queue(), ^{
                AVAudioSession *session = [AVAudioSession sharedInstance];
                NSError *err = nil;
                [session setCategory:AVAudioSessionCategoryRecord mode:AVAudioSessionModeMeasurement options:0 error:&err];
                [session setPreferredSampleRate:(double)audio_mic_sr error:&err];
                [session setPreferredIOBufferDuration:(double)audio_mic_req_frames / (double)audio_mic_sr error:&err];
                [session setActive:YES error:&err];
                @synchronized(audio_lock()) {
                    if (atomic_load(&audio_mic_keep_session)) {
                        audio_mic_configure_and_start_locked(audio_mic_sr, audio_mic_req_frames);
                    }
                }
            });
        }];
    });
}

static ns_bool audio_mic_activate_ios_session(i32 sample_rate, i32 buffer_frames, ns_bool raw_mode) {
    __block ns_bool ok = false;
    char msg[512];
    msg[0] = '\0';
    char *msg_ptr = msg;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    audio_session_watch();
    audio_mic_install_ios_observers();
    dispatch_async(audio_session_queue(), ^{
        @autoreleasepool {
            AVAudioSession *session = [AVAudioSession sharedInstance];
            NSError *err = nil;
            AVAudioSessionMode mode = raw_mode ? AVAudioSessionModeMeasurement : AVAudioSessionModeVoiceChat;
            BOOL res = [session setCategory:AVAudioSessionCategoryRecord mode:mode options:0 error:&err];
            if (res) res = [session setPreferredSampleRate:(double)sample_rate error:&err];
            if (res) res = [session setPreferredIOBufferDuration:(double)buffer_frames / (double)sample_rate error:&err];
            if (res) res = [session setActive:YES error:&err];
            ok = res ? true : false;
            atomic_store(&audio_session_live, res ? true : false);
            if (!res) {
                const char *utf8 = [[err localizedDescription] UTF8String];
                snprintf(msg_ptr, 512, "%s", utf8 ? utf8 : "failed to activate iOS record session");
            }
        }
        dispatch_semaphore_signal(done);
    });
    audio_session_wait(done);
    if (!ok) {
        @synchronized(audio_lock()) {
            audio_set_error([NSString stringWithUTF8String:msg[0] ? msg : "failed to activate iOS record session"]);
        }
    }
    return ok;
}
#endif

ns_bool audio_mic_start(i32 sample_rate, i32 buffer_frames, ns_bool raw_mode) {
    @autoreleasepool {
        if (sample_rate <= 0) sample_rate = 48000;
        if (buffer_frames < 64) buffer_frames = 240;
        if (buffer_frames > 2048) buffer_frames = 2048;
#if AUDIO_SESSION
        atomic_store(&audio_mic_keep_session, true);
        if (!audio_mic_activate_ios_session(sample_rate, buffer_frames, raw_mode)) {
            atomic_store(&audio_mic_keep_session, false);
            return false;
        }
#else
        (void)raw_mode;
#endif
        @synchronized(audio_lock()) {
            audio_clear_error();
            ns_bool ok = audio_mic_configure_and_start_locked(sample_rate, buffer_frames);
#if AUDIO_SESSION
            if (!ok) atomic_store(&audio_mic_keep_session, false);
#endif
            return ok;
        }
    }
}

void audio_mic_stop(void) {
    @autoreleasepool {
#if AUDIO_SESSION
        atomic_store(&audio_mic_keep_session, false);
#endif
        @synchronized(audio_lock()) {
            audio_mic_teardown_unit_locked();
            audio_mic_set_standby(false);
            audio_clear_error();
        }
        if (audio_mic_sem) dispatch_semaphore_signal(audio_mic_sem);
    }
}

void audio_mic_set_standby(ns_bool enabled) {
    u32 generation = atomic_load_explicit(&audio_mic_generation, memory_order_relaxed);
    if ((generation & 1u) != (enabled ? 1u : 0u)) {
        atomic_store_explicit(&audio_mic_generation, generation + 1u, memory_order_release);
    }
}

static bool audio_mic_input_ready(void) {
    u32 generation = atomic_load_explicit(&audio_mic_generation, memory_order_acquire);
    return generation == atomic_load_explicit(&audio_mic_published_generation, memory_order_acquire);
}

ns_bool audio_mic_is_running(void) {
    return atomic_load_explicit(&audio_mic_active, memory_order_acquire) != 0;
}

i32 audio_mic_available(void) {
    if (!audio_mic_input_ready()) return 0;
    u32 wr = atomic_load_explicit(&audio_mic_wr, memory_order_acquire);
    u32 rd = atomic_load_explicit(&audio_mic_rd, memory_order_relaxed);
    return (i32)(wr - rd);
}

i32 audio_mic_read(f32 *out, i32 max_samples) {
    if (!out || max_samples <= 0 || !audio_mic_input_ready()) return 0;
    u32 wr = atomic_load_explicit(&audio_mic_wr, memory_order_acquire);
    u32 rd = atomic_load_explicit(&audio_mic_rd, memory_order_relaxed);
    u32 avail = wr - rd;
    if (avail == 0) return 0;
    u32 take = (u32)max_samples < avail ? (u32)max_samples : avail;
    u32 idx = rd & AUDIO_MIC_RING_MASK;
    u32 first = AUDIO_MIC_RING_CAP - idx;
    if (take <= first) {
        memcpy(out, audio_mic_ring + idx, (size_t)take * sizeof(f32));
    } else {
        memcpy(out, audio_mic_ring + idx, (size_t)first * sizeof(f32));
        memcpy(out + first, audio_mic_ring, (size_t)(take - first) * sizeof(f32));
    }
    atomic_store_explicit(&audio_mic_rd, rd + take, memory_order_release);
    return (i32)take;
}

i32 audio_mic_wait(i32 min_samples, i32 timeout_ms) {
    if (min_samples <= 0) min_samples = 1;
    i32 avail = audio_mic_available();
    if (avail >= min_samples || !audio_mic_is_running()) return avail;
    if (!audio_mic_sem) return avail;
    atomic_store_explicit(&audio_mic_wait_frames, min_samples, memory_order_relaxed);
    atomic_store_explicit(&audio_mic_sem_pending, 0, memory_order_release);
    avail = audio_mic_available();
    if (avail >= min_samples || !audio_mic_is_running()) return avail;
    dispatch_time_t deadline = timeout_ms <= 0
        ? DISPATCH_TIME_NOW
        : dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_ms * NSEC_PER_MSEC);
    dispatch_semaphore_wait(audio_mic_sem, deadline);
    atomic_store_explicit(&audio_mic_sem_pending, 0, memory_order_relaxed);
    return audio_mic_available();
}

i32 audio_mic_sample_rate(void) {
    return audio_mic_sr;
}

i32 audio_mic_overruns(void) {
    return atomic_load_explicit(&audio_mic_overruns_count, memory_order_relaxed);
}

const char *audio_mic_device_name(void) {
    return audio_mic_dev_name;
}

// ===========================================================================
// macOS Core Audio AudioServerPlugIn virtual microphone bridge (ns_mic)
// ===========================================================================

#if TARGET_OS_OSX
#define NS_MIC_MAGIC 0x4E534D50u
#define NS_MIC_VERSION 1u
#define NS_MIC_PROP_PCM ((AudioObjectPropertySelector)'nspc')
#define NS_MIC_PROP_STATUS ((AudioObjectPropertySelector)'nsst')
#define NS_MIC_PROP_CONTROL ((AudioObjectPropertySelector)'nscf')
#define NS_MIC_MAX_PUSH_FRAMES 4096u

typedef struct ns_mic_pcm_hdr {
    u32 magic;
    u32 version;
    u32 sample_rate;
    u32 frame_count;
} ns_mic_pcm_hdr;

typedef struct ns_mic_status_pkt {
    u32 magic;
    u32 version;
    i32 active_clients;
    i32 ring_fill_frames;
    i32 ring_capacity_frames;
    u32 reserved;
    u64 total_read_frames;
    u32 underruns;
    u32 overruns;
    u32 sample_rate;
    u32 pad;
} ns_mic_status_pkt;

typedef struct ns_mic_ctrl_pkt {
    u32 magic;
    u32 cmd;
} ns_mic_ctrl_pkt;

static AudioObjectID audio_vmic_dev_id = kAudioObjectUnknown;
static u8 audio_vmic_tx_buf[sizeof(ns_mic_pcm_hdr) + NS_MIC_MAX_PUSH_FRAMES * sizeof(f32)];
static ns_mic_status_pkt audio_vmic_last_status;
static u64 audio_vmic_last_probe_ms = 0;

static u64 audio_vmic_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000ULL + (u64)(ts.tv_nsec / 1000000LL);
}

static AudioObjectID audio_vmic_find_device(void) {
    AudioObjectPropertyAddress list_addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list_addr, 0, NULL, &size) != noErr || size == 0) {
        return kAudioObjectUnknown;
    }
    UInt32 count = size / sizeof(AudioObjectID);
    AudioObjectID *devs = (AudioObjectID *)malloc(size);
    if (!devs) return kAudioObjectUnknown;
    AudioObjectID found = kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &list_addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            if (audio_osx_device_is_vmic(devs[i])) {
                found = devs[i];
                break;
            }
        }
    }
    free(devs);
    return found;
}

// Only the streaming worker uses the cached device. Menu actions can run
// concurrently and must recheck the UID before changing the input route.
static AudioObjectID audio_vmic_lookup_device(void) {
    if (audio_vmic_dev_id != kAudioObjectUnknown) return audio_vmic_dev_id;
    u64 now = audio_vmic_now_ms();
    if (audio_vmic_last_probe_ms != 0 && (now - audio_vmic_last_probe_ms) < 500ULL) {
        return kAudioObjectUnknown;
    }
    audio_vmic_last_probe_ms = now;
    audio_vmic_dev_id = audio_vmic_find_device();
    return audio_vmic_dev_id;
}

static const AudioObjectPropertyAddress audio_default_input = {
    kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, NS_AUDIO_ELEMENT_MAIN
};

ns_bool audio_vmic_is_default_input(void) {
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    return AudioObjectGetPropertyData(kAudioObjectSystemObject, &audio_default_input, 0, NULL, &size, &dev) == noErr &&
           dev != kAudioObjectUnknown && audio_osx_device_is_vmic(dev);
}

ns_bool audio_vmic_set_default_input(void) {
    AudioObjectID dev = audio_vmic_find_device();
    if (dev == kAudioObjectUnknown) return false;
    return AudioObjectSetPropertyData(kAudioObjectSystemObject, &audio_default_input, 0, NULL, sizeof(dev), &dev) == noErr;
}

static bool audio_vmic_read_status(ns_mic_status_pkt *out) {
    AudioObjectID dev = audio_vmic_lookup_device();
    if (dev == kAudioObjectUnknown) return false;
    AudioObjectPropertyAddress addr = {
        NS_MIC_PROP_STATUS,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    CFDataRef data = NULL;
    UInt32 size = sizeof(data);
    OSStatus st = AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &data);
    if (st != noErr || !data) {
        audio_vmic_dev_id = kAudioObjectUnknown;
        audio_vmic_last_probe_ms = 0;
        if (data) CFRelease(data);
        return false;
    }
    bool ok = false;
    if ((size_t)CFDataGetLength(data) >= sizeof(ns_mic_status_pkt)) {
        memcpy(out, CFDataGetBytePtr(data), sizeof(ns_mic_status_pkt));
        ok = (out->magic == NS_MIC_MAGIC && out->version == NS_MIC_VERSION);
    }
    CFRelease(data);
    if (ok) audio_vmic_last_status = *out;
    return ok;
}

ns_bool audio_vmic_available(void) {
    ns_mic_status_pkt st;
    memset(&st, 0, sizeof(st));
    return audio_vmic_read_status(&st) ? true : false;
}

i32 audio_vmic_push(const f32 *samples, i32 count) {
    if (!samples || count <= 0) return 0;
    AudioObjectID dev = audio_vmic_lookup_device();
    if (dev == kAudioObjectUnknown) return -1;
    if ((u32)count > NS_MIC_MAX_PUSH_FRAMES) count = (i32)NS_MIC_MAX_PUSH_FRAMES;
    ns_mic_pcm_hdr hdr;
    hdr.magic = NS_MIC_MAGIC;
    hdr.version = NS_MIC_VERSION;
    hdr.sample_rate = 48000u;
    hdr.frame_count = (u32)count;
    size_t total = sizeof(hdr) + (size_t)count * sizeof(f32);
    memcpy(audio_vmic_tx_buf, &hdr, sizeof(hdr));
    memcpy(audio_vmic_tx_buf + sizeof(hdr), samples, (size_t)count * sizeof(f32));
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, audio_vmic_tx_buf, (CFIndex)total, kCFAllocatorNull);
    if (!data) return -1;
    AudioObjectPropertyAddress addr = {
        NS_MIC_PROP_PCM,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    OSStatus st = AudioObjectSetPropertyData(dev, &addr, 0, NULL, sizeof(data), &data);
    CFRelease(data);
    if (st != noErr) {
        audio_vmic_dev_id = kAudioObjectUnknown;
        audio_vmic_last_probe_ms = 0;
        return -1;
    }
    return count;
}

ns_bool audio_vmic_flush(void) {
    AudioObjectID dev = audio_vmic_lookup_device();
    if (dev == kAudioObjectUnknown) return false;
    ns_mic_ctrl_pkt cmd;
    cmd.magic = NS_MIC_MAGIC;
    cmd.cmd = 1u;
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, (const UInt8 *)&cmd, (CFIndex)sizeof(cmd), kCFAllocatorNull);
    if (!data) return false;
    AudioObjectPropertyAddress addr = {
        NS_MIC_PROP_CONTROL,
        kAudioObjectPropertyScopeGlobal,
        NS_AUDIO_ELEMENT_MAIN
    };
    OSStatus st = AudioObjectSetPropertyData(dev, &addr, 0, NULL, sizeof(data), &data);
    CFRelease(data);
    if (st != noErr) {
        audio_vmic_dev_id = kAudioObjectUnknown;
        audio_vmic_last_probe_ms = 0;
        return false;
    }
    return true;
}

i32 audio_vmic_clients(void) {
    ns_mic_status_pkt st;
    if (!audio_vmic_read_status(&st)) return 0;
    return st.active_clients;
}

i32 audio_vmic_buffered_frames(void) {
    ns_mic_status_pkt st;
    if (!audio_vmic_read_status(&st)) return 0;
    return st.ring_fill_frames;
}

i64 audio_vmic_total_read(void) {
    ns_mic_status_pkt st;
    if (!audio_vmic_read_status(&st)) return 0;
    return (i64)st.total_read_frames;
}

i32 audio_vmic_underruns(void) {
    ns_mic_status_pkt st;
    if (!audio_vmic_read_status(&st)) return 0;
    return (i32)st.underruns;
}
#else
ns_bool audio_vmic_available(void) { return false; }
ns_bool audio_vmic_is_default_input(void) { return false; }
ns_bool audio_vmic_set_default_input(void) { return false; }
i32 audio_vmic_push(const f32 *samples, i32 count) { (void)samples; (void)count; return -1; }
ns_bool audio_vmic_flush(void) { return false; }
i32 audio_vmic_clients(void) { return 0; }
i32 audio_vmic_buffered_frames(void) { return 0; }
i64 audio_vmic_total_read(void) { return 0; }
i32 audio_vmic_underruns(void) { return 0; }
#endif
