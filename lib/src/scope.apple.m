#import <Foundation/Foundation.h>
#include "scope.h"

i32 scope_download_file(const char *url, const char *dest_path, i32 timeout_ms) {
    @autoreleasepool {
        if (!url || !url[0] || !dest_path || !dest_path[0]) return -1;
        NSString *url_str = [NSString stringWithUTF8String:url];
        NSURL *nsurl = url_str ? [NSURL URLWithString:url_str] : nil;
        if (!nsurl || !nsurl.host) return -1;
        NSString *scheme = nsurl.scheme.lowercaseString;
        if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) return -1;

        NSString *dest = [NSString stringWithUTF8String:dest_path];
        if (!dest) return -1;

        NSTimeInterval timeout = (timeout_ms > 0 ? timeout_ms : 20000) / 1000.0;
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl
                                                           cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                       timeoutInterval:timeout];
        req.HTTPMethod = @"GET";
        [req setValue:@"ns_scope/0.1" forHTTPHeaderField:@"User-Agent"];

        __block i32 result = -1;
        __block NSData *payload = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        NSURLSessionDataTask *task =
            [NSURLSession.sharedSession dataTaskWithRequest:req
                                          completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                if (!error && [response isKindOfClass:NSHTTPURLResponse.class]) {
                    result = (i32)((NSHTTPURLResponse *)response).statusCode;
                    if (result <= 0) result = -1;
                    payload = data;
                } else {
                    result = -1;
                }
                dispatch_semaphore_signal(sem);
            }];
        [task resume];

        dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout * 1.2 * NSEC_PER_SEC));
        if (dispatch_semaphore_wait(sem, deadline) != 0) {
            [task cancel];
            return -2;
        }
        if (result >= 200 && result < 300) {
            if (!payload) payload = [NSData data];
            NSString *parent = [dest stringByDeletingLastPathComponent];
            if (parent.length > 0) {
                [NSFileManager.defaultManager createDirectoryAtPath:parent
                                        withIntermediateDirectories:YES
                                                         attributes:nil
                                                              error:nil];
            }
            NSError *write_err = nil;
            if (![payload writeToFile:dest options:NSDataWritingAtomic error:&write_err]) {
                return -3;
            }
        }
        return result;
    }
}
