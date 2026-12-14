#pragma once
#include "ns_type.h"
typedef struct camera_frame {
    i32 width, height;
    i64 sequence;
    f64 timestamp;
} camera_frame;
i32 camera_permission(void);
void camera_request_permission(void);
ns_bool camera_open(i32 position, i32 fps);
void camera_close(void);
i32 camera_status(void);
ns_bool camera_read_rgba(u8 *data, i32 capacity, camera_frame *info);
ns_bool camera_record_start(const char *path);
void camera_record_stop(void);
i32 camera_record_status(void);
f64 camera_record_duration(void);
const char *camera_last_error(void);
ns_bool camera_tracking_open(void);
ns_bool camera_tracking_open_room(void);
enum {
    CAMERA_ROOM_WIDE = 1,
    CAMERA_ROOM_ULTRAWIDE = 2,
    CAMERA_ROOM_TELEPHOTO = 4,
    CAMERA_ROOM_CROP_2X = 8
};
i32 camera_tracking_room_views(void);
i32 camera_tracking_room_view(void);
ns_bool camera_tracking_open_room_view(i32 choice);
ns_bool camera_tracking_room_video(u32 luma, u32 chroma, f32 *info, i32 info_count);
void camera_tracking_close(void);
f64 camera_tracking_read(u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after);
f64 camera_tracking_preview(u8 *rgb, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after);
f64 camera_tracking_room(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after);
f64 camera_tracking_room_pose(f32 *pose, i32 count, i32 side);
void camera_tracking_cancel_photo(void);
f64 camera_tracking_room_photo(u8 *sample, i32 capacity, i32 side, f32 *pose, i32 pose_count, f64 after);
