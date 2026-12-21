#include "ns_project.h"
#include "ns_test.h"

#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

static char *read_text(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return ns_null;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size < 0) {
        fclose(file);
        return ns_null;
    }
    char *text = malloc((size_t)size + 1);
    if (!text) {
        fclose(file);
        return ns_null;
    }
    size_t read = fread(text, 1, (size_t)size, file);
    fclose(file);
    text[read] = '\0';
    return text;
}

static ns_bool text_has(const char *path, const char *needle) {
    char *text = read_text(path);
    ns_bool found = text && strstr(text, needle) != ns_null;
    free(text);
    return found;
}

static ns_bool append_text(const char *path, const char *text) {
    FILE *file = fopen(path, "ab");
    if (!file) return false;
    ns_bool ok = fwrite(text, 1, strlen(text), file) == strlen(text);
    return fclose(file) == 0 && ok;
}

static ns_bool replace_text_after(const char *path, const char *anchor, const char *needle, const char *replacement) {
    char *source = read_text(path);
    if (!source) return false;
    char *start = strstr(source, anchor);
    char *found = start ? strstr(start, needle) : ns_null;
    if (!found) {
        free(source);
        return false;
    }
    size_t prefix_len = (size_t)(found - source);
    size_t needle_len = strlen(needle);
    size_t replacement_len = strlen(replacement);
    size_t suffix_len = strlen(found + needle_len);
    char *updated = malloc(prefix_len + replacement_len + suffix_len + 1);
    if (!updated) {
        free(source);
        return false;
    }
    memcpy(updated, source, prefix_len);
    memcpy(updated + prefix_len, replacement, replacement_len);
    memcpy(updated + prefix_len + replacement_len, found + needle_len, suffix_len + 1);
    FILE *file = fopen(path, "wb");
    ns_bool ok = file && fwrite(updated, 1, prefix_len + replacement_len + suffix_len, file) ==
                                  prefix_len + replacement_len + suffix_len;
    if (file && fclose(file) != 0) ok = false;
    free(updated);
    free(source);
    return ok;
}

static void path(char out[PATH_MAX], const char *root, const char *suffix) {
    snprintf(out, PATH_MAX, "%s/%s", root, suffix);
}

// The packaged paths a manifest declares. `ns project` resolves them from the
// manifest; a spec built by hand states them the same way, relative to root.
static ns_str *asset_paths(const char *relative) {
    ns_str *paths = ns_null;
    if (relative) ns_array_push(paths, ns_str_cstr((i8*)relative));
    return paths;
}

// Every `<id> /* name */ = {isa = ...` definition in a project names a
// distinct object; two files sharing an id make Xcode drop one of them.
static ns_bool file_reference_ids_unique(const char *file) {
    FILE *f = fopen(file, "rb");
    if (!f) return false;
    static char text[1 << 22];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = '\0';
    static char ids[8192][25];
    i32 count = 0;
    for (const char *p = strstr(text, "\n\t\t4E535052"); p; p = strstr(p + 1, "\n\t\t4E535052")) {
        const char *id = p + 3;
        const char *eol = strchr(id, '\n');
        const char *def = strstr(id, " = {");
        if (!def || (eol && def > eol)) continue;
        if (count >= 8192) return false;
        memcpy(ids[count], id, 24);
        ids[count][24] = '\0';
        for (i32 i = 0; i < count; ++i) {
            if (strcmp(ids[i], ids[count]) == 0) {
                fprintf(stderr, "duplicate Xcode object id %s\n", ids[count]);
                return false;
            }
        }
        count++;
    }
    return count > 0;
}

static ns_project_spec app_spec(const char *root, const char *runtime, const char *linked, ns_str *assets) {
    return (ns_project_spec){
        .assets = assets,
        .kind = NS_PROJECT_APP,
        .root = ns_str_cstr((i8*)root),
        .manifest = ns_str_cstr((i8*)"ns.mod"),
        .source_dir = ns_str_cstr((i8*)root),
        .name = ns_str_cstr((i8*)"Demo & App"),
        .safe_name = ns_str_cstr((i8*)"demo-app"),
        .version = ns_str_cstr((i8*)"1.2.3"),
        .linked_source = ns_str_cstr((i8*)linked),
        .ns_executable = ns_str_cstr((i8*)"/tmp/ns tools/bin/ns"),
        .runtime_root = ns_str_cstr((i8*)runtime),
    };
}

int main(void) {
    ns_str safe = ns_project_safe_name(ns_str_cstr(" 42 Weird_Name!? "));
    ns_expect(ns_str_equals(safe, ns_str_cstr("project-42-weird-name")),
              "project names normalize deterministically for IDE and bundle identifiers.");

    char runtime[PATH_MAX];
    ns_expect(getcwd(runtime, sizeof(runtime)) != ns_null, "project test resolves runtime fixture root.");

    char app_root[] = "/tmp/ns-project-app-XXXXXX";
    ns_expect(mkdtemp(app_root) != ns_null, "project test creates app fixture directory.");
    char app_assets[PATH_MAX], app_asset_file[PATH_MAX];
    path(app_assets, app_root, "assets");
    path(app_asset_file, app_root, "assets/project-asset.txt");
    ns_expect(mkdir(app_assets, 0755) == 0 && append_text(app_asset_file, "bundled\n"),
              "project test creates a project asset fixture.");
    char apple_dir[PATH_MAX], services[PATH_MAX];
    path(apple_dir, app_root, "apple");
    path(services, app_root, "apple/BonjourServices.txt");
    ns_expect(mkdir(apple_dir, 0755) == 0 && append_text(services, "_example._tcp\n_example._udp\n"),
              "project test creates additional service declarations.");
    ns_project_spec app = app_spec(
        app_root, runtime,
        "use std\nuse task\nuse net\nuse storage\nuse compress\nuse audio\nfn main() { print(`generated`) }\n",
        asset_paths("assets"));
#if defined(__APPLE__)
    char app_icon_source[PATH_MAX];
    path(app_icon_source, runtime, "lib/assets/latin_mono.png");
    app.icon = ns_str_cstr((i8*)app_icon_source);
#endif

    ns_expect(ns_project_generate_xcode(&app), "Xcode app project generation succeeds.");
    ns_expect(ns_project_generate_visual_studio(&app), "Visual Studio app project generation succeeds.");

    char pbx[PATH_MAX], linked[PATH_MAX], xlocal[PATH_MAX], xgenerated[PATH_MAX], bridge_header[PATH_MAX];
    char view_osx[PATH_MAX], view_ios[PATH_MAX], view_gamepad[PATH_MAX], os_ios[PATH_MAX];
    char gpu_metal[PATH_MAX], ui_native[PATH_MAX], net_native[PATH_MAX], io_apple[PATH_MAX], io_header[PATH_MAX];
    char storage_db[PATH_MAX], storage_apple[PATH_MAX], storage_module[PATH_MAX];
    char compress_native[PATH_MAX], compress_header[PATH_MAX], compress_module[PATH_MAX];
    char audio_native[PATH_MAX], audio_header[PATH_MAX], audio_module[PATH_MAX];
    char task_module[PATH_MAX], net_module[PATH_MAX], ui_asset[PATH_MAX], bitmap_asset[PATH_MAX], ios_plist[PATH_MAX];
    char vision_plist[PATH_MAX], swift_app[PATH_MAX], hands_swift[PATH_MAX];
    char app_icon_json[PATH_MAX], app_icon_png[PATH_MAX], vision_icon_json[PATH_MAX];
    char vision_middle_image[PATH_MAX], vision_back_image[PATH_MAX];
    char sln[PATH_MAX], vcx[PATH_MAX], vlocal[PATH_MAX], vgenerated[PATH_MAX];
    path(pbx, app_root, "bin/demo-app.xcodeproj/project.pbxproj");
    path(linked, app_root, "bin/demo-app.nsproject/Generated/LinkedProject.ns");
    path(xlocal, app_root, "bin/demo-app.nsproject/Config/NS.Local.xcconfig");
    path(xgenerated, app_root, "bin/demo-app.nsproject/Config/NS.Generated.xcconfig");
    path(bridge_header, app_root, "bin/demo-app.nsproject/Sources/NSBridge.h");
    path(view_osx, app_root, "bin/demo-app.nsproject/Native/src/view.osx.m");
    path(view_ios, app_root, "bin/demo-app.nsproject/Native/src/view.ios.m");
    path(view_gamepad, app_root, "bin/demo-app.nsproject/Native/src/view.gamepad.apple.m");
    path(os_ios, app_root, "bin/demo-app.nsproject/Native/src/os.ios.m");
    path(gpu_metal, app_root, "bin/demo-app.nsproject/Native/src/gpu.metal.m");
    path(ui_native, app_root, "bin/demo-app.nsproject/Native/src/ui.c");
    path(net_native, app_root, "bin/demo-app.nsproject/Native/src/net.c");
    path(io_apple, app_root, "bin/demo-app.nsproject/Native/src/io.image.apple.c");
    path(io_header, app_root, "bin/demo-app.nsproject/Native/include/io.internal.h");
    path(storage_db, app_root, "bin/demo-app.nsproject/Native/src/storage.db.c");
    path(storage_apple, app_root, "bin/demo-app.nsproject/Native/src/storage.apple.m");
    path(storage_module, app_root, "bin/demo-app.nsproject/Resources/storage.ns");
    path(compress_native, app_root, "bin/demo-app.nsproject/Native/src/compress.c");
    path(compress_header, app_root, "bin/demo-app.nsproject/Native/include/compress.h");
    path(compress_module, app_root, "bin/demo-app.nsproject/Resources/compress.ns");
    path(audio_native, app_root, "bin/demo-app.nsproject/Native/src/audio.apple.m");
    path(audio_header, app_root, "bin/demo-app.nsproject/Native/include/audio.h");
    path(audio_module, app_root, "bin/demo-app.nsproject/Resources/audio.ns");
    path(task_module, app_root, "bin/demo-app.nsproject/Resources/task.ns");
    path(net_module, app_root, "bin/demo-app.nsproject/Resources/net.ns");
    path(ui_asset, app_root, "bin/demo-app.nsproject/Resources/latin_mono.json");
    path(bitmap_asset, app_root, "bin/demo-app.nsproject/Resources/bitmap_zh_cn.png");
    path(ios_plist, app_root, "bin/demo-app.nsproject/Info/iOS-Info.plist");
    path(vision_plist, app_root, "bin/demo-app.nsproject/Info/visionOS-Info.plist");
    path(swift_app, app_root, "bin/demo-app.nsproject/Sources/NSApp.swift");
    path(hands_swift, app_root, "bin/demo-app.nsproject/Native/src/view.hands.vision.swift");
    path(app_icon_json, app_root, "bin/demo-app.nsproject/Resources/Assets.xcassets/AppIcon.appiconset/Contents.json");
    path(app_icon_png, app_root, "bin/demo-app.nsproject/Resources/Assets.xcassets/AppIcon.appiconset/AppIcon-mac-16.png");
    path(vision_icon_json, app_root, "bin/demo-app.nsproject/Resources/Assets.xcassets/AppIcon.solidimagestack/Contents.json");
    path(vision_middle_image, app_root,
         "bin/demo-app.nsproject/Resources/Assets.xcassets/AppIcon.solidimagestack/Middle.solidimagestacklayer/Content.imageset/AppIcon-vision-1024.jpg");
    path(vision_back_image, app_root,
         "bin/demo-app.nsproject/Resources/Assets.xcassets/AppIcon.solidimagestack/Back.solidimagestacklayer/Content.imageset/AppIcon-vision-1024.jpg");
    path(sln, app_root, "bin/demo-app.sln");
    path(vcx, app_root, "bin/demo-app.vcxproj");
    path(vlocal, app_root, "bin/demo-app.nsproject/Config/NS.Local.props");
    path(vgenerated, app_root, "bin/demo-app.nsproject/Config/NS.Generated.props");

    ns_expect(text_has(pbx, "SDKROOT = macosx"), "Xcode project contains a macOS target.");
    ns_expect(text_has(pbx, "SDKROOT = iphoneos"), "Xcode project contains an iOS target.");
    ns_expect(text_has(pbx, "SDKROOT = xros"), "Xcode project contains a visionOS target.");
    ns_expect(text_has(pbx, "path = \"demo-app.nsproject\"") && !text_has(pbx, "../demo-app.nsproject"),
              "Xcode project resolves its managed sibling directory from SRCROOT.");
    ns_expect(text_has(pbx, "name = \"Project Sources\"") && text_has(pbx, app_root),
              "Xcode project navigator exposes the real Nano Script source directory.");
    ns_expect(text_has(pbx, "name = \"assets\"") && text_has(pbx, "assets in Resources") &&
                  text_has(pbx, app_assets) && text_has(pbx, "NSProjectAssets = \"assets\";"),
              "Xcode app targets bundle each packaged project path as a folder resource under its own name.");
    ns_expect(text_has(pbx, "Native/src/view.ios.m") && text_has(pbx, "Native/src/os.ios.m") &&
                  text_has(pbx, "Native/src/ui.c") && text_has(pbx, "Native/src/net.c"),
              "Xcode native targets compile the embedded view, UI, OS, and network forwarders.");
    ns_expect(text_has(pbx, "4E5350520000002800000007 /* simd.ns */") &&
                  text_has(pbx, "4E5350520000002800000132 /* net.ns */") &&
                  !text_has(pbx, "4E5350520000002800000007 /* net.ns */"),
              "Xcode runtime modules use distinct file-reference IDs.");
    ns_expect(file_reference_ids_unique(pbx),
              "every Xcode file reference and build file has its own ID.");
    ns_expect(text_has(pbx, "Runtime/src/ns_cpu.c") && text_has(pbx, "ns_cpu.c in Sources"),
              "Xcode app targets compile the ns_cpu interpreter into the embedded runtime.");
    ns_expect(access(view_ios, R_OK) == 0 && access(view_gamepad, R_OK) == 0 &&
                  access(os_ios, R_OK) == 0 && access(gpu_metal, R_OK) == 0 &&
                  access(ui_native, R_OK) == 0 && access(net_native, R_OK) == 0 &&
                  access(io_apple, R_OK) == 0 && access(io_header, R_OK) == 0,
              "Xcode project copies Apple feature sources into the managed project.");
    ns_expect(text_has(pbx, "io.image.apple.c in Sources") &&
                  text_has(pbx, "\"-framework\", ImageIO") &&
                  text_has(pbx, "\"-framework\", CoreGraphics") &&
                  !text_has(pbx, "stb_image"),
              "Xcode app targets use native ImageIO/CoreGraphics image codecs without stb_image.");
    ns_expect(text_has(view_ios, "multipleTouchEnabled = YES"),
              "iOS application views accept simultaneous touch contacts.");
    ns_expect(text_has(view_ios, "delaysTouchesEnded = NO"),
              "iOS gesture recognizers deliver each touch end without waiting for the whole gesture.");
    ns_expect(access(storage_db, R_OK) == 0 && access(storage_apple, R_OK) == 0 && access(storage_module, R_OK) == 0 &&
                  text_has(pbx, "storage.ns in Resources") && text_has(pbx, "-lsqlite3"),
              "Xcode app targets embed UserDefaults KV storage and platform SQLite.");
    ns_expect(access(compress_native, R_OK) == 0 && access(compress_header, R_OK) == 0 &&
                  access(compress_module, R_OK) == 0 && text_has(pbx, "compress.ns in Resources") &&
                  !text_has(pbx, "zstd") && text_has(pbx, "-lz"),
              "Xcode app targets embed zlib compression and nothing else.");
    ns_expect(access(audio_native, R_OK) == 0 && access(audio_header, R_OK) == 0 && access(audio_module, R_OK) == 0 &&
                  text_has(pbx, "audio.ns in Resources") && text_has(pbx, "audio.apple.m in Sources") &&
                  text_has(pbx, "-framework\", AVFAudio"),
              "Xcode app targets embed AVFAudio playback.");
    ns_expect(text_has(pbx, "view.gamepad.apple.m in Sources") &&
                  text_has(pbx, "-framework\", GameController"),
              "Xcode app targets embed standard gamepad input.");
    ns_expect(access(task_module, R_OK) == 0 && access(net_module, R_OK) == 0 &&
                  text_has(pbx, "task.ns in Resources") && text_has(pbx, "net.ns in Resources"),
              "Xcode app targets bundle the task and network module declarations.");
    ns_expect(text_has(view_osx, "dispatch_sync(dispatch_get_main_queue(), create_view)") &&
                  text_has(view_osx, "if (view_osx_hosted)") &&
                  text_has(view_osx, "dispatch_semaphore_wait(view_osx_done") &&
                  text_has(view_osx, "setProcessName:application_name") &&
                  text_has(view_osx, "NSRunningApplication currentApplication") &&
                  text_has(view_osx, "makeFirstResponder:view_mtk_view") &&
                  text_has(view_osx, "[NSApp finishLaunching]"),
              "embedded macOS view creation and lifecycle stay on the AppKit main thread.");
    ns_expect(text_has(gpu_metal, "if ([NSThread isMainThread]) attach_view()") &&
                  text_has(gpu_metal, "dispatch_sync(dispatch_get_main_queue(), attach_view)") &&
                  text_has(gpu_metal, "setMaximumDrawableCount:GPU_SWAP_BUFFER_COUNT") &&
                  text_has(gpu_metal, "setDisplaySyncEnabled:GPU_PRESENT_SYNC_INTERVAL != 0") &&
                  text_has(gpu_metal, "dispatch_semaphore_create(GPU_SWAP_BUFFER_COUNT)"),
              "embedded Metal setup stays on the main thread and defaults to vsync triple buffering.");
    ns_expect(text_has(gpu_metal, "mtl_v2_mem_create") &&
                  text_has(gpu_metal, "mtl_v2_bind_root") &&
                  text_has(gpu_metal, "mtl_v2_ensure_pipeline"),
              "embedded Metal uses the v2 address, root, and cached-state renderer.");
    ns_expect(text_has(gpu_metal, "MTLResourceStorageModeMemoryless") &&
                  text_has(gpu_metal, "texture->transient_render_target") &&
                  text_has(gpu_metal, "MTLStoreActionDontCare"),
              "embedded Metal keeps render-target-only attachments memoryless and discards their stores.");
    ns_expect(text_has(gpu_metal, "texture->type != TEXTURE_3D") &&
                  text_has(gpu_metal, "bytesPerImage:image"),
              "embedded Metal passes bytesPerImage only for 3D textures, so iOS compressed uploads stay intact.");
    ns_expect(text_has(gpu_metal, "storageMode == MTLStorageModePrivate") &&
                  text_has(gpu_metal, "copyFromBuffer:staging") &&
                  text_has(gpu_metal, "compressed texture upload"),
              "embedded Metal uploads block-compressed textures with a private blit on every Apple platform.");
    ns_expect(text_has(gpu_metal, "if (nil == _state.cmd_encoder) return;"),
              "embedded Metal state calls tolerate an unavailable screen drawable.");
    ns_expect(text_has(view_ios, "CGSize drawable = metal_view.drawableSize") &&
                  text_has(view_ios, "framebuffer_width = (i32)(drawable.width + 0.5)"),
              "embedded iOS view metrics use the exact Metal drawable extent.");
    ns_expect(text_has(ui_native, "gpu_set_viewport(0, 0, framebuffer_width, framebuffer_height)") &&
                  text_has(ui_native, "gpu_set_scissor(0, 0, framebuffer_width, framebuffer_height)") &&
                  text_has(ui_native, "gpu_set_shader(r->shader)") &&
                  text_has(ui_native, "gpu_set_texture_table(textures, 2)") &&
                  text_has(ui_native, "gpu_set_storage(r->storage)") &&
                  text_has(ui_native, "gpu_draw_vertices("),
              "embedded UI uses v2 storage and draws its frame with one shader under a framebuffer scissor.");
    ns_expect(text_has(ui_native, "\"../Resources\""),
              "embedded UI resolves its font atlas from a generated macOS application bundle.");
    char embedded_ffi[PATH_MAX];
    path(embedded_ffi, app_root, "bin/demo-app.nsproject/Runtime/src/ns_embedded_ffi.c");
    ns_expect(text_has(embedded_ffi, "extern void ui_flush(void *, ui_color_rgba *);") &&
                  text_has(embedded_ffi, "extern ns_bool ui_load_builtin_bitmap_font(void *);") &&
                  text_has(embedded_ffi, "{ \"ui_load_bitmap_font\", (void *)ui_load_bitmap_font,") &&
                  text_has(embedded_ffi, "extern u32 gpu_shader_compute_create") &&
                  text_has(embedded_ffi, "extern void gpu_draw_vertices") &&
                  text_has(embedded_ffi, "extern i32 os_platform(void);") &&
                  text_has(embedded_ffi, "{ \"os_platform\", (void *)os_platform,") &&
                  text_has(embedded_ffi, "extern i32 net_tcp_connect(const char *, i32);") &&
                  text_has(embedded_ffi, "{ \"net_tcp_connect\", (void *)net_tcp_connect,") &&
                  text_has(embedded_ffi, "embedded native function is not forwarded: %.*s.%.*s") &&
                  !text_has(embedded_ffi, "ui_scene_"),
              "embedded forwarding preserves native ABIs and names missing functions precisely.");
    ns_expect(access(ui_asset, R_OK) == 0 && access(bitmap_asset, R_OK) == 0 &&
                  text_has(pbx, "latin_mono.json in Resources") &&
                  text_has(pbx, "bitmap_font.json in Resources") &&
                  text_has(pbx, "bitmap_zh_cn.png in Resources") &&
                  text_has(pbx, "pingfang_sc.png in Resources"),
              "Xcode app targets bundle the UI runtime assets.");
#if defined(__APPLE__)
    ns_expect(text_has(pbx, "App Icon Assets in Resources") && text_has(pbx, "ASSETCATALOG_COMPILER_APPICON_NAME = AppIcon"),
              "Xcode app targets compile the generated AppIcon asset catalog.");
    ns_expect(text_has(app_icon_json, "AppIcon-ios-1024.png") && text_has(app_icon_json, "AppIcon-mac-512@2x.png") &&
                  access(app_icon_png, R_OK) == 0,
              "Xcode project generation creates the iOS and macOS AppIcon set from the manifest icon.");
    ns_expect(text_has(vision_icon_json, "Middle.solidimagestacklayer") &&
                  text_has(vision_icon_json, "Back.solidimagestacklayer") &&
                  access(vision_middle_image, R_OK) == 0 && access(vision_back_image, R_OK) == 0,
              "Xcode project generation creates a valid multi-layer visionOS AppIcon stack from the manifest icon.");
#endif
    ns_expect(text_has(ios_plist, "<string>_example._tcp</string>") &&
                  text_has(ios_plist, "<string>_example._udp</string>") &&
                  text_has(ios_plist, "<string>_nsprofile._tcp</string>") &&
                  !text_has(vision_plist, "_example._tcp"),
              "iOS app Bonjour services preserve profiler discovery and stay platform scoped.");
    ns_expect(text_has(ios_plist, "UIInterfaceOrientationPortraitUpsideDown") &&
                  text_has(ios_plist, "UISupportedInterfaceOrientations~ipad"),
              "Xcode iOS app declares every supported phone and tablet orientation.");
    ns_expect(text_has(vision_plist, "UIApplicationSupportsMultipleScenes") &&
                  text_has(vision_plist, "NSWorldSensingUsageDescription") &&
                  text_has(bridge_header, "view_ios_set_host_view") &&
                  text_has(view_ios, "view_ios_set_host_view"),
              "visionOS app can open an immersive space and host the Metal view in SwiftUI.");
    ns_expect(access(hands_swift, R_OK) == 0 &&
                  text_has(pbx, "view.hands.vision.swift in Sources") &&
                  text_has(pbx, "sourcecode.swift; name = \"view.hands.vision.swift\"; path = \"Native/src/view.hands.vision.swift\"") &&
                  text_has(hands_swift, "view_hand_joint_position") &&
                  text_has(vision_plist, "NSHandsTrackingUsageDescription"),
              "generated Apple apps embed the generic hand skeleton backend and visionOS permission.");
    ns_expect(text_has(swift_app, "addRenderContext(commandBuffer") &&
                  text_has(swift_app, "drawMaskOnStencilAttachment") &&
                  text_has(swift_app, "endEncoding(commandEncoder") &&
                  text_has(swift_app, "drawableRenderContextStencilFormat") &&
                  text_has(swift_app, "queryDrawables()") &&
                  text_has(swift_app, "guard !drawables.isEmpty") &&
                  !text_has(swift_app, "defer { frame.endSubmission() }") &&
                  text_has(swift_app, "immersionStyle(selection: .constant(.full), in: .full)"),
              "visionOS full immersion presents through the drawable render context.");
    ns_expect(text_has(ui_native, "hud_center_enable") &&
                  text_has(ui_native, "UI_HUD_DISTANCE_METRES") &&
                  text_has(view_ios, "view_ios_metal_view.hidden = YES"),
              "visionOS HUD is a stereo plane in front of the head and the window is hidden.");
    ns_expect(ns_project_orientation_from_name(ns_str_cstr("portrait")) == NS_PROJECT_ORIENTATION_PORTRAIT &&
                  ns_project_orientation_from_name(ns_str_cstr("portrait_upside_down")) ==
                      NS_PROJECT_ORIENTATION_PORTRAIT_UPSIDE_DOWN &&
                  ns_project_orientation_from_name(ns_str_cstr("landscape_left")) ==
                      NS_PROJECT_ORIENTATION_LANDSCAPE_LEFT &&
                  ns_project_orientation_from_name(ns_str_cstr("landscape_right")) ==
                      NS_PROJECT_ORIENTATION_LANDSCAPE_RIGHT &&
                  ns_project_orientation_from_name(ns_str_cstr("diagonal")) == NS_PROJECT_ORIENTATION_NONE &&
                  ns_project_orientation_from_name(ns_str_cstr("")) == NS_PROJECT_ORIENTATION_NONE,
              "manifest orientation names map to the mobile orientations a project can enable.");
    ns_expect(text_has(xgenerated, "NS_BUNDLE_IDENTIFIER = ns.demo-app"), "Xcode project uses the sanitized bundle identifier.");
    ns_expect(text_has(xgenerated, "NS_EXECUTABLE = /tmp/ns\\ tools/bin/ns") &&
                  !text_has(xgenerated, "NS_EXECUTABLE = \""),
              "Xcode configuration escapes executable paths without embedding shell-breaking quotes.");
    ns_expect(text_has(xgenerated, "-Wno-shorten-64-to-32") && !text_has(xgenerated, "ZSTD") &&
                  !text_has(pbx, "\"-framework\", AppIntents") &&
                  text_has(pbx, "NSProjectGeneratorVersion = 24") &&
                  text_has(pbx, "XROS_DEPLOYMENT_TARGET = 26.0"),
              "Xcode configuration keeps intentional embedded ABI narrowing quiet without linking unused AppIntents services.");
    ns_expect(text_has(pbx, "Cook Textures") && text_has(pbx, "--platform") &&
                  text_has(pbx, "$UNLOCALIZED_RESOURCES_FOLDER_PATH"),
              "Xcode cooks textures for the actual SDK in the packaged resource directory.");
    ns_expect(text_has(bridge_header, "#ifndef NS_BRIDGE_H") && !text_has(bridge_header, "#pragma once"),
              "Xcode bridging header uses an include guard without main-file pragma warnings.");
    char bridge_source[PATH_MAX];
    path(bridge_source, app_root, "bin/demo-app.nsproject/Sources/NSBridge.c");
    ns_expect(text_has(bridge_source, "chdir(resource_root)"),
              "Xcode app execution resolves relative project assets from the application bundle.");
    ns_expect(text_has(pbx, "NS.Generated.xcconfig"), "Xcode project imports generated configuration.");
    ns_expect(text_has(linked, "print(`generated`)"), "Xcode project writes linked NS source.");
    ns_expect(text_has(sln, "Visual Studio Version 17"), "Visual Studio 2022 solution is generated.");
    ns_expect(text_has(vcx, "<ConfigurationType>Makefile</ConfigurationType>"), "Visual Studio project is NMake-based.");
    ns_expect(text_has(vcx, "$(NSExecutable)&quot; build"), "Visual Studio app delegates builds to ns build.");
    ns_expect(text_has(vcx, "Exclude=\"$(NSProjectRoot)\\bin\\**\\*\""), "Visual Studio source wildcard excludes bin.");

    ns_expect(append_text(pbx, "\n// PBX USER SENTINEL\n") && append_text(xlocal, "\n// XCODE LOCAL SENTINEL\n") &&
                  append_text(sln, "\r\n# SLN USER SENTINEL\r\n") && append_text(vcx, "\r\n<!-- VCX USER SENTINEL -->\r\n") &&
                  append_text(vlocal, "\r\n<!-- VS LOCAL SENTINEL -->\r\n"),
              "project test adds simulated user edits.");

    app.linked_source = ns_str_cstr((i8*)"use std\nfn main() { print(`refreshed`) }\n");
    app.ns_executable = ns_str_cstr((i8*)"C:\\Program Files\\ns\\ns.exe");
    ns_expect(ns_project_generate_xcode(&app) && ns_project_generate_visual_studio(&app),
              "project regeneration succeeds.");
    ns_expect(text_has(pbx, "PBX USER SENTINEL") && text_has(xlocal, "XCODE LOCAL SENTINEL"),
              "Xcode regeneration preserves project and local configuration edits.");
    ns_expect(text_has(sln, "SLN USER SENTINEL") && text_has(vcx, "VCX USER SENTINEL") && text_has(vlocal, "VS LOCAL SENTINEL"),
              "Visual Studio regeneration preserves solution, project, and local property edits.");
    ns_expect(text_has(linked, "print(`refreshed`)") && !text_has(linked, "print(`generated`)"),
              "Xcode regeneration refreshes linked source.");
    ns_expect(text_has(vgenerated, "C:\\Program Files\\ns\\ns.exe"),
              "Visual Studio regeneration refreshes generated properties.");

    ns_expect(replace_text_after(pbx, "4E5350520000004800000015 /* Debug */", "DEVELOPMENT_TEAM = \"\";",
                                 "DEVELOPMENT_TEAM = IOSDEBUG1;") &&
                  replace_text_after(pbx, "4E5350520000004800000016 /* Release */", "DEVELOPMENT_TEAM = \"\";",
                                     "DEVELOPMENT_TEAM = IOSRELSE2;") &&
                  replace_text_after(pbx, "NSProjectGeneratorVersion = 24;", "NSProjectGeneratorVersion = 24;",
                                     "NSProjectGeneratorVersion = 18;"),
              "project test simulates iOS signing choices before a structural refresh.");
    ns_expect(ns_project_generate_xcode(&app), "Xcode structural project refresh succeeds.");
    ns_expect(text_has(pbx, "DEVELOPMENT_TEAM = \"IOSDEBUG1\";") &&
                  text_has(pbx, "DEVELOPMENT_TEAM = \"IOSRELSE2\";"),
              "Xcode structural refresh preserves iOS development teams by configuration.");

    char landscape_root[] = "/tmp/ns-project-landscape-app-XXXXXX";
    ns_expect(mkdtemp(landscape_root) != ns_null, "project test creates landscape app fixture directory.");
    ns_project_spec landscape = app_spec(landscape_root, runtime, "use std\nfn main() {}\n", ns_null);
    landscape.orientations = NS_PROJECT_ORIENTATION_LANDSCAPE_LEFT | NS_PROJECT_ORIENTATION_LANDSCAPE_RIGHT;
    ns_expect(ns_project_generate_xcode(&landscape), "Xcode landscape app project generation succeeds.");
    char landscape_plist[PATH_MAX];
    path(landscape_plist, landscape_root, "bin/demo-app.nsproject/Info/iOS-Info.plist");
    ns_expect(text_has(landscape_plist, "UIInterfaceOrientationLandscapeLeft") &&
                  text_has(landscape_plist, "UIInterfaceOrientationLandscapeRight") &&
                  !text_has(landscape_plist, "UIInterfaceOrientationPortrait"),
              "a declared orientation set disables every orientation the manifest leaves out.");

    char native_only_root[] = "/tmp/ns-project-native-only-app-XXXXXX";
    ns_expect(mkdtemp(native_only_root) != ns_null, "project test creates native-only app fixture directory.");
    ns_project_spec native_only = app_spec(native_only_root, runtime, "use http\nfn main() {}\n", ns_null);
    ns_expect(!ns_project_generate_xcode(&native_only),
              "generated portable Apple apps reject an external FFI module.");

    char hosted_root[] = "/tmp/ns-project-hosted-app-XXXXXX";
    ns_expect(mkdtemp(hosted_root) != ns_null, "project test creates hosted app fixture directory.");
    ns_project_spec hosted = app_spec(hosted_root, runtime, "use view\nfn main() {}\n", ns_null);
    ns_expect(ns_project_generate_xcode(&hosted), "Xcode eval app project generation succeeds before switching modes.");
    char hosted_pbx[PATH_MAX];
    path(hosted_pbx, hosted_root, "bin/demo-app.xcodeproj/project.pbxproj");
    ns_expect(text_has(hosted_pbx, "SDKROOT = iphoneos") && text_has(hosted_pbx, "isa = PBXNativeTarget;"),
              "Xcode eval app starts with portable native targets.");
    hosted.host_build = true;
    ns_expect(ns_project_generate_xcode(&hosted), "Xcode hosted app project generation succeeds.");
    ns_expect(text_has(hosted_pbx, "NS Build") && text_has(hosted_pbx, "NS Test") &&
                  text_has(hosted_pbx, "isa = PBXLegacyTarget;") && !text_has(hosted_pbx, "isa = PBXNativeTarget;"),
              "Xcode hosted app replaces eval targets and delegates build and test to the host ns toolchain.");
    ns_expect(!text_has(hosted_pbx, "SDKROOT = iphoneos"),
              "Xcode hosted app does not claim unsupported portable Apple targets.");
    hosted.host_build = false;
    ns_expect(ns_project_generate_xcode(&hosted), "Xcode generated legacy app upgrade succeeds.");
    ns_expect(text_has(hosted_pbx, "SDKROOT = iphoneos") && text_has(hosted_pbx, "isa = PBXNativeTarget;") &&
                  !text_has(hosted_pbx, "isa = PBXLegacyTarget;") && text_has(hosted_pbx, "Project Sources"),
              "Xcode upgrades an ns-generated legacy app to native multi-platform targets.");

    char link_root[] = "/tmp/ns-project-link-native-XXXXXX";
    ns_expect(mkdtemp(link_root) != ns_null, "project test creates link-native app fixture directory.");
    ns_project_spec linked_app = app_spec(link_root, runtime, "use view\nfn main() {}\n", ns_null);
    linked_app.link_native = true;
    ns_expect(ns_project_generate_xcode(&linked_app), "Xcode link-native app project generation succeeds.");
    char linked_pbx[PATH_MAX], linked_bridge[PATH_MAX], linked_xc[PATH_MAX];
    path(linked_pbx, link_root, "bin/demo-app.xcodeproj/project.pbxproj");
    path(linked_bridge, link_root, "bin/demo-app.nsproject/Sources/NSBridge.c");
    path(linked_xc, link_root, "bin/demo-app.nsproject/Config/NS.Generated.xcconfig");
    ns_expect(text_has(linked_bridge, "ns_program_main") && !text_has(linked_bridge, "ns_eval"),
              "Xcode link-native app calls the compiled program instead of evaluating source.");
    ns_expect(text_has(linked_pbx, "Compile NS Program") && text_has(linked_pbx, "--embed-main") &&
                  text_has(linked_pbx, "--macho-platform") && text_has(linked_pbx, "mkdir -p \\\"$DERIVED_FILE_DIR\\\""),
              "Xcode link-native app compiles LinkedProject.ns to a Mach-O object during the build.");
    ns_expect(text_has(linked_pbx, "ns_program.o") && text_has(linked_pbx, "ns_strtab.o") &&
                  !text_has(linked_xc, "ns_program.o"),
              "Xcode link-native app links the compiled program object once, on the target, not via xcconfig inheritance.");

    linked_app.linked_source = ns_str_cstr((i8*)"use os\nfn main() { os_git_embedded() }\n");
    ns_expect(ns_project_generate_xcode(&linked_app), "Xcode embedded Git app refresh succeeds.");
    ns_expect(text_has(linked_pbx, "os.git.c in Sources") && text_has(linked_pbx, "os.ssh.c in Sources") &&
                  text_has(linked_pbx, "os.git.build.sh") &&
                  text_has(linked_pbx, "iphoneos|iphonesimulator") &&
                  text_has(linked_xc, "NS_GIT_EMBEDDED=1") && text_has(linked_xc, "libns_git.a"),
              "Git opt-in builds and statically links the sandboxed mobile backend.");
    linked_app.linked_source = ns_str_cstr((i8*)"use os\nfn main() {}\n");
    ns_expect(ns_project_generate_xcode(&linked_app) && !text_has(linked_xc, "NS_GIT_EMBEDDED=1"),
              "apps without the explicit Git opt-in do not acquire third-party dependencies.");
    char linked_ios_plist[PATH_MAX], linked_mac_plist[PATH_MAX];
    path(linked_ios_plist, link_root, "bin/demo-app.nsproject/Info/iOS-Info.plist");
    path(linked_mac_plist, link_root, "bin/demo-app.nsproject/Info/macOS-Info.plist");
    ns_expect(text_has(linked_ios_plist, "<key>CFBundleDisplayName</key><string>demo-app</string>"),
              "without display_name the app is labelled with its identifier.");
    linked_app.display_name = ns_str_cstr((i8*)"Demo & App");
    ns_expect(ns_project_generate_xcode(&linked_app) &&
                  text_has(linked_ios_plist, "<key>CFBundleDisplayName</key><string>Demo &amp; App</string>") &&
                  text_has(linked_mac_plist, "<key>CFBundleDisplayName</key><string>Demo &amp; App</string>") &&
                  text_has(linked_ios_plist, "$(PRODUCT_BUNDLE_IDENTIFIER)"),
              "display_name labels the app, escaped, without changing its identifier.");
    linked_app.display_name = ns_str_null;
    ns_expect(!text_has(linked_ios_plist, "UIFileSharingEnabled"),
              "apps that keep no documents do not appear in the Files app.");
    linked_app.linked_source = ns_str_cstr((i8*)"use os\nfn main() { os_documents_dir(\"demo\") }\n");
    ns_expect(ns_project_generate_xcode(&linked_app) && text_has(linked_ios_plist, "UIFileSharingEnabled") &&
                  text_has(linked_ios_plist, "LSSupportsOpeningDocumentsInPlace") &&
                  !text_has(linked_mac_plist, "UIFileSharingEnabled"),
              "os_documents_dir publishes the iOS Documents folder to the Files app.");

    char emu_root[] = "/tmp/ns-project-link-emu-XXXXXX";
    ns_expect(mkdtemp(emu_root) != ns_null, "project test creates emu app fixture directory.");
    ns_project_spec emu_app = app_spec(emu_root, runtime, "use view\nfn main() {}\n", ns_null);
    ns_expect(ns_project_generate_xcode(&emu_app), "Xcode eval app project generation succeeds before switching to emu.");
    emu_app.link_emu = true;
    ns_expect(ns_project_generate_xcode(&emu_app), "Xcode emu app project generation succeeds.");
    char emu_pbx[PATH_MAX], emu_bridge[PATH_MAX], emu_cpu[PATH_MAX];
    path(emu_pbx, emu_root, "bin/demo-app.xcodeproj/project.pbxproj");
    path(emu_bridge, emu_root, "bin/demo-app.nsproject/Sources/NSBridge.c");
    path(emu_cpu, emu_root, "bin/demo-app.nsproject/Runtime/src/ns_cpu.c");
    ns_expect(text_has(emu_pbx, "Build NS Image") && text_has(emu_pbx, "--cpu -o") &&
                  text_has(emu_pbx, "LinkedProject.nsc") && text_has(emu_pbx, "ShippedPatch.nsc") &&
                  !text_has(emu_pbx, "Compile NS Program") && !text_has(emu_pbx, "ns_program.o"),
              "Xcode emu app switches to a build phase that writes the ns_cpu image into the bundle.");
    ns_expect(text_has(emu_bridge, "ns_cpu_load") && text_has(emu_bridge, "ns_embedded_cpu_resolve") &&
                  text_has(emu_bridge, "ns_cpu_run_main") && !text_has(emu_bridge, "ns_eval(") &&
                  !text_has(emu_bridge, "ns_program_main"),
              "Xcode emu app runs the image on ns_cpu with the embedded native call shims.");
    ns_expect(access(emu_cpu, R_OK) == 0, "Xcode emu app copies ns_cpu.c into its embedded runtime.");
    char emu_fp4_hdr[PATH_MAX], emu_wg_hdr[PATH_MAX], emu_wgsl_hdr[PATH_MAX], emu_dl_hdr[PATH_MAX];
    path(emu_fp4_hdr, emu_root, "bin/demo-app.nsproject/Runtime/include/ns_fp4.h");
    path(emu_wg_hdr, emu_root, "bin/demo-app.nsproject/Runtime/include/ns_workgroup.h");
    path(emu_wgsl_hdr, emu_root, "bin/demo-app.nsproject/Runtime/include/ns_wgsl.h");
    path(emu_dl_hdr, emu_root, "bin/demo-app.nsproject/Runtime/include/ns_dl.h");
    ns_expect(access(emu_fp4_hdr, R_OK) == 0 && access(emu_wg_hdr, R_OK) == 0 &&
                  access(emu_wgsl_hdr, R_OK) == 0 && access(emu_dl_hdr, R_OK) == 0,
              "Xcode project runtime copies ns_fp4.h, ns_workgroup.h, ns_wgsl.h and ns_dl.h.");
    ns_expect(!text_has(emu_bridge, "ns_patch_update"), "Xcode app without a patch URL never checks for patches.");
    char emu_patch[PATH_MAX];
    path(emu_patch, emu_root, "bin/demo-app.nsproject/Runtime/src/ns_patch.c");
    emu_app.patch_url = ns_str_cstr("http://10.0.0.2:8080/games/demo \"app\".nsapp");
    emu_app.patch_name = ns_str_cstr("demo-app");
    emu_app.patch_base_version = 7;
    ns_expect(ns_project_generate_xcode(&emu_app), "Xcode emu app with a patch URL generates.");
    ns_expect(text_has(emu_bridge, "ns_patch_update(&config, &state)") &&
                  text_has(emu_bridge, "http://10.0.0.2:8080/games/demo \\\"app\\\".nsapp") &&
                  text_has(emu_bridge, "ns_app_patch_base = 7u") && text_has(emu_bridge, "NS_PATCH_MODE_EMU") &&
                  text_has(emu_bridge, "ns_app_fallback(resource_root, \"LinkedProject.nsc\"") &&
                  access(emu_patch, R_OK) == 0,
              "Xcode emu app installs the newest patch before it loads its image, and falls back when it does not load.");
    emu_app.link_emu = false;
    ns_expect(ns_project_generate_xcode(&emu_app) && text_has(emu_bridge, "NS_PATCH_MODE_EVAL") &&
                  text_has(emu_bridge, "ns_app_enter(resource_root, \"LinkedProject.ns\""),
              "Xcode eval app checks the same patch URL for its linked source.");
    char emu_linked[PATH_MAX], emu_shipped[PATH_MAX];
    path(emu_linked, emu_root, "bin/demo-app.nsproject/Generated/LinkedProject.ns");
    path(emu_shipped, emu_root, "bin/demo-app.nsproject/Generated/ShippedPatch.ns");
    {
        const char *shipped_program = "fn main() { print(`shipped-patch`) }\n";
        FILE *shipped_file = fopen(emu_shipped, "wb");
        ns_expect(shipped_file &&
                      fwrite(shipped_program, 1, strlen(shipped_program), shipped_file) == strlen(shipped_program) &&
                      fclose(shipped_file) == 0 && ns_project_generate_xcode(&emu_app) &&
                      text_has(emu_linked, "shipped-patch") && !text_has(emu_linked, "use view"),
                  "Xcode eval app runs the shipped patch program.");
        remove(emu_shipped);
    }
    emu_app.patch_url = ns_str_null;
    ns_expect(ns_project_generate_xcode(&emu_app) && !text_has(emu_pbx, "Build NS Image") &&
                  text_has(emu_bridge, "ns_eval("),
              "Xcode app switches from emu back to the interpreter.");

    char library_root[] = "/tmp/ns-project-library-XXXXXX";
    ns_expect(mkdtemp(library_root) != ns_null, "project test creates library fixture directory.");
    ns_project_spec library = app_spec(library_root, runtime, "", ns_null);
    library.kind = NS_PROJECT_LIBRARY;
    ns_expect(ns_project_generate_xcode(&library), "Xcode library utility project generation succeeds.");
    ns_expect(ns_project_generate_visual_studio(&library), "Visual Studio library utility project generation succeeds.");
    char library_pbx[PATH_MAX], library_vcx[PATH_MAX];
    path(library_pbx, library_root, "bin/demo-app.xcodeproj/project.pbxproj");
    path(library_vcx, library_root, "bin/demo-app.vcxproj");
    ns_expect(text_has(library_pbx, "NS Build") && text_has(library_pbx, "NS Test"),
              "Xcode library project exposes host build and test utility targets.");
    ns_expect(text_has(library_vcx, "$(NSExecutable)&quot; test"),
              "Visual Studio library Build action runs ns test.");

    return 0;
}
