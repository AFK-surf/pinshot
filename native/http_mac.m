#import "mac_platform.h"

extern void mb_post(const char *, const char *, size_t, const uint8_t *, size_t);

#define HTTP_MOST (4 * 1024 * 1024)

static void tell(int32_t id, long status, NSString *why, NSData *body) {
  NSDictionary *head = @{@"do" : @"http", @"id" : @(id), @"status" : @(status), @"err" : why};
  NSData *json = [NSJSONSerialization dataWithJSONObject:head options:0 error:nil];
  mb_post("ps", json.bytes, json.length, body.bytes, body.length);
}

static NSString *whyOf(NSError *e) {
  if (![e.domain isEqualToString:NSURLErrorDomain]) return @"network";
  switch (e.code) {
    case NSURLErrorTimedOut: return @"timeout";
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed: return @"dns";
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNetworkConnectionLost:
    case NSURLErrorNotConnectedToInternet: return @"connect";
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid: return @"tls";
    default: return @"network";
  }
}

// (a key in the headers never goes on to where a redirect points: the redirect's answer is taken as it is)
@interface PSNoRedirect : NSObject <NSURLSessionTaskDelegate>
@end
@implementation PSNoRedirect
- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *))completionHandler {
  completionHandler(nil);
}
@end

static NSURLSession *httpSession(void) {
  static NSURLSession *s;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSURLSessionConfiguration *c = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    c.timeoutIntervalForResource = 90;
    s = [NSURLSession sessionWithConfiguration:c delegate:[PSNoRedirect new] delegateQueue:nil];
  });
  return s;
}

int32_t ps_http(int32_t id, const uint8_t *verb, int64_t verb_len, const uint8_t *url, int64_t url_len,
                const uint8_t *headers, int64_t headers_len, const uint8_t *body, int64_t body_len,
                int32_t timeout_ms) {
  NSURL *u = [NSURL URLWithString:ps_nsstr(url, url_len)];
  if (!u) return 0;
  NSString *scheme = u.scheme.lowercaseString;
  BOOL local = [u.host isEqualToString:@"127.0.0.1"] || [u.host isEqualToString:@"localhost"];
  if (!([scheme isEqualToString:@"https"] || ([scheme isEqualToString:@"http"] && local))) return 0;
  NSMutableURLRequest *r = [NSMutableURLRequest requestWithURL:u];
  r.HTTPMethod = ps_nsstr(verb, verb_len);
  r.timeoutInterval = (timeout_ms > 0 ? timeout_ms : 15000) / 1000.0;
  r.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  NSString *hs = ps_nsstr(headers, headers_len);
  for (NSString *line in [hs componentsSeparatedByString:@"\r\n"]) {
    NSRange colon = [line rangeOfString:@":"];
    if (colon.location == NSNotFound) continue;
    NSString *k = [[line substringToIndex:colon.location] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    NSString *v =
        [[line substringFromIndex:colon.location + 1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (k.length) [r setValue:v forHTTPHeaderField:k];
  }
  if (body && body_len > 0) r.HTTPBody = [NSData dataWithBytes:body length:(NSUInteger)body_len];
  NSURLSession *s = httpSession();
  NSURLSessionDataTask *t = [s dataTaskWithRequest:r
                                 completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
                                   if (err) {
                                     tell(id, 0, whyOf(err), nil);
                                   } else if (data.length > HTTP_MOST) {
                                     tell(id, 0, @"large", nil);
                                   } else {
                                     long status = [resp isKindOfClass:NSHTTPURLResponse.class]
                                                       ? (long)((NSHTTPURLResponse *)resp).statusCode
                                                       : 0;
                                     tell(id, status, status ? @"" : @"network", data);
                                   }
                                 }];
  [t resume];
  return 1;
}
