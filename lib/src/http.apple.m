#import <Foundation/Foundation.h>
#include "http.h"
#include <string.h>

enum { NS_HTTP_FETCH_CAP = 16, NS_HTTP_BODY_LIMIT = 524288 };

@interface NSHttpFetchSlot : NSObject
@property (nonatomic) int status;
@property (nonatomic, copy) NSString *body;
@end
@implementation NSHttpFetchSlot
#if !__has_feature(objc_arc)
- (void)dealloc {
    [_body release];
    [super dealloc];
}
#endif
@end

static NSHttpFetchSlot *fetch_slots[NS_HTTP_FETCH_CAP];
static int fetch_ids[NS_HTTP_FETCH_CAP];
static int next_fetch_id = 1;
static NSObject *fetch_lock(void) {
    static NSObject *lock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ lock = [NSObject new]; });
    return lock;
}

static int find_slot_index(int handle) {
    if (handle <= 0) return -1;
    for (int i = 0; i < NS_HTTP_FETCH_CAP; i++) {
        if (fetch_slots[i] && fetch_ids[i] == handle) return i;
    }
    return -1;
}

int http_fetch_start(const char *method, const char *url, const char *headers,
                     const char *body, int timeout_ms) {
    @autoreleasepool {
        if (!url || !url[0]) return 0;
        NSString *urlStr = [NSString stringWithUTF8String:url];
        NSURL *nsurl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsurl || !nsurl.host || !([nsurl.scheme isEqualToString:@"https"] || [nsurl.scheme isEqualToString:@"http"])) {
            return 0;
        }
        NSString *methodStr = (method && method[0]) ? [NSString stringWithUTF8String:method] : @"GET";
        NSTimeInterval timeout = (timeout_ms > 0 ? timeout_ms : 10000) / 1000.0;
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl
                                                           cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                       timeoutInterval:timeout];
        req.HTTPMethod = methodStr ?: @"GET";
        if (headers && headers[0]) {
            NSString *hdrStr = [NSString stringWithUTF8String:headers];
            for (NSString *line in [hdrStr componentsSeparatedByString:@"\n"]) {
                NSRange colon = [line rangeOfString:@":"];
                if (colon.location == NSNotFound) continue;
                NSString *k = [[line substringToIndex:colon.location] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
                NSString *v = [[line substringFromIndex:colon.location + 1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if (k.length) [req setValue:v forHTTPHeaderField:k];
            }
        }
        if (body && body[0]) {
            req.HTTPBody = [[NSString stringWithUTF8String:body] dataUsingEncoding:NSUTF8StringEncoding];
        }
        NSHttpFetchSlot *slot = [NSHttpFetchSlot new];
        slot.status = 0;
        slot.body = @"";
        int handle = 0;
        @synchronized(fetch_lock()) {
            for (int i = 0; i < NS_HTTP_FETCH_CAP; i++) {
                if (!fetch_slots[i]) {
                    handle = next_fetch_id++;
                    if (next_fetch_id <= 0) next_fetch_id = 1;
                    fetch_slots[i] = slot;
                    fetch_ids[i] = handle;
                    break;
                }
            }
        }
        if (!handle) {
#if !__has_feature(objc_arc)
            [slot release];
#endif
            return 0;
        }
#if !__has_feature(objc_arc)
        [slot retain];
#endif
        [[NSURLSession.sharedSession dataTaskWithRequest:req
                                       completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            @autoreleasepool {
                int code = -1;
                NSString *text = @"";
                if (!error && [response isKindOfClass:NSHTTPURLResponse.class]) {
                    code = (int)((NSHTTPURLResponse *)response).statusCode;
                    if (code <= 0) code = -1;
                }
                if (data && data.length > 0) {
                    NSUInteger len = MIN(data.length, (NSUInteger)NS_HTTP_BODY_LIMIT);
                    if (len < data.length) {
                        const unsigned char *bytes = (const unsigned char *)data.bytes;
                        while (len > 0 && (bytes[len] & 0xC0) == 0x80) len--;
                    }
                    NSData *slice = (len == data.length) ? data : [data subdataWithRange:NSMakeRange(0, len)];
                    NSString *decoded = [[NSString alloc] initWithData:slice encoding:NSUTF8StringEncoding];
                    if (decoded) {
                        text = decoded;
#if !__has_feature(objc_arc)
                        [decoded autorelease];
#endif
                    }
                }
                @synchronized(fetch_lock()) {
                    slot.body = text;
                    slot.status = code;
                }
#if !__has_feature(objc_arc)
                [slot release];
#endif
            }
        }] resume];
        return handle;
    }
}

int http_fetch_status(int handle) {
    @synchronized(fetch_lock()) {
        int idx = find_slot_index(handle);
        return idx >= 0 ? fetch_slots[idx].status : -2;
    }
}

const char *http_fetch_body(int handle) {
    static _Thread_local char buf[NS_HTTP_BODY_LIMIT + 1];
    @synchronized(fetch_lock()) {
        int idx = find_slot_index(handle);
        if (idx < 0 || !fetch_slots[idx].body) {
            buf[0] = '\0';
            return buf;
        }
        if (![fetch_slots[idx].body getCString:buf maxLength:sizeof(buf) encoding:NSUTF8StringEncoding]) {
            buf[0] = '\0';
        }
        return buf;
    }
}

void http_fetch_release(int handle) {
    @synchronized(fetch_lock()) {
        int idx = find_slot_index(handle);
        if (idx >= 0) {
#if !__has_feature(objc_arc)
            [fetch_slots[idx] release];
#endif
            fetch_slots[idx] = nil;
            fetch_ids[idx] = 0;
        }
    }
}
