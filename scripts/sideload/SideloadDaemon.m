// SPDX-License-Identifier: MIT
#import <CoreFoundation/CoreFoundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <dlfcn.h>
#import <errno.h>
#import <ifaddrs.h>
#import <mach/mach.h>
#import <math.h>
#import <netinet/in.h>
#import <arpa/inet.h>
#import <objc/runtime.h>
#import <poll.h>
#import <signal.h>
#import <spawn.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/wait.h>
#import <unistd.h>

#include "SideloadCore.h"
#include "AstonCameraAbi.h"
#include "AstonCameraPreview.h"
#include "AstonCameraFocus.h"
#include "AstonCameraPipe.h"
#include "AstonCameraRecovery.h"

extern char **environ;

@interface NSObject (UniXNUSideloadPrivate)
+ (id)defaultWorkspace;
- (NSArray *)allInstalledApplications;
- (NSArray *)allApplications;
- (NSArray *)placeholderApplications;
- (BOOL)uninstallApplication:(NSString *)bundleID withOptions:(NSDictionary *)options;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)isPlaceholder;
- (NSString *)applicationIdentifier;
- (NSString *)localizedName;
- (NSString *)shortVersionString;
- (NSString *)applicationType;
- (NSURL *)bundleURL;
@end

static dispatch_queue_t gOpQueue;
static dispatch_queue_t gNetQueue;
static uint16_t gListenPort = 8787;
static NSString *const kTempDir = @"/private/var/tmp/unixnu-sideload";
static NSString *const kAppInstPath = @"/usr/libexec/unixnu-appinst";
static NSString *const kSelfAppIpaPath = @"/private/var/ngpu/etc/wifi/UniXNUSideload.ipa";
static NSString *const kSelfAppBundleID = @"org.unixnu.sideload";
static int gJetsamRc = -999;
static BOOL gSelfAppInstalled = NO;
static NSString *gSelfAppLog = @"not checked";

typedef int (*sl_memorystatus_control_fn)(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);

struct sl_memlimit_props {
    int32_t memlimit_active;
    uint32_t memlimit_active_attr;
    int32_t memlimit_inactive;
    uint32_t memlimit_inactive_attr;
};

static int sl_raise_jetsam_limit(pid_t pid, int32_t limit_mb) {
    sl_memorystatus_control_fn fn = (sl_memorystatus_control_fn)dlsym(RTLD_DEFAULT, "memorystatus_control");
    if (!fn) return -1;
    struct sl_memlimit_props props = {limit_mb, 0u, limit_mb, 0u};
    int rc = fn(7u /* MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES */, (int32_t)pid, 0u, &props, sizeof(props));
    if (rc != 0) {
        rc = fn(5u /* MEMORYSTATUS_CMD_SET_JETSAM_HIGH_WATER_MARK */, (int32_t)pid, (uint32_t)limit_mb, NULL, 0);
    }
    return rc;
}

static void sl_ensure_core_frameworks(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
        dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
    });
}

static id sl_workspace(void) {
    sl_ensure_core_frameworks();
    Class cls = objc_getClass("LSApplicationWorkspace");
    if (!cls || ![cls respondsToSelector:@selector(defaultWorkspace)]) return nil;
    return [cls defaultWorkspace];
}

static ssize_t sl_socket_read(void *ctx, void *buf, size_t cap) {
    int fd = *(int *)ctx;
    for (;;) {
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

static bool sl_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static void sl_send_response(int fd, int code, const char *reason, const char *ctype, const void *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Access-Control-Allow-Origin: *\r\n"
                        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                        "Access-Control-Allow-Headers: Content-Type\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        code, reason, ctype, body_len);
    if (hlen > 0) {
        if (sl_write_all(fd, hdr, (size_t)hlen) && body && body_len > 0) {
            (void)sl_write_all(fd, body, body_len);
        }
    }
}

static void sl_send_json_obj(int fd, int code, const char *reason, id obj) {
    NSError *err = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:obj options:NSJSONWritingPrettyPrinted error:&err];
    if (!data) {
        const char *fallback = "{\"ok\":false,\"error\":\"json serialization failed\"}\n";
        sl_send_response(fd, 500, "Internal Server Error", "application/json; charset=utf-8", fallback, strlen(fallback));
        return;
    }
    sl_send_response(fd, code, reason, "application/json; charset=utf-8", data.bytes, data.length);
}

static NSDictionary<NSString *, NSDictionary *> *sl_scan_applications_dir(void) {
    NSMutableDictionary<NSString *, NSDictionary *> *result = [NSMutableDictionary dictionary];
    NSFileManager *fm = NSFileManager.defaultManager;
    NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:@"/Applications" error:nil];
    for (NSString *name in items) {
        if (![name hasSuffix:@".app"]) continue;
        NSString *appPath = [@"/Applications" stringByAppendingPathComponent:name];
        NSString *plistPath = [appPath stringByAppendingPathComponent:@"Info.plist"];
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
        if (![info isKindOfClass:[NSDictionary class]]) continue;
        NSString *bid = info[@"CFBundleIdentifier"];
        if (![bid isKindOfClass:[NSString class]] || bid.length == 0) continue;
        NSString *disp = info[@"CFBundleDisplayName"];
        if (![disp isKindOfClass:[NSString class]] || disp.length == 0) disp = info[@"CFBundleName"];
        if (![disp isKindOfClass:[NSString class]] || disp.length == 0) {
            disp = [name stringByDeletingPathExtension];
        }
        BOOL isHidden = NO;
        id sbTags = info[@"SBAppTags"];
        if ([sbTags isKindOfClass:[NSArray class]] && [(NSArray *)sbTags containsObject:@"hidden"]) {
            isHidden = YES;
        }
        id uiElem = info[@"LSUIElement"];
        if ([uiElem respondsToSelector:@selector(boolValue)] && [uiElem boolValue]) {
            isHidden = YES;
        }
        id bgOnly = info[@"LSBackgroundOnly"];
        if ([bgOnly respondsToSelector:@selector(boolValue)] && [bgOnly boolValue]) {
            isHidden = YES;
        }
        result[bid] = @{
            @"bundle_id": bid,
            @"name": disp,
            @"path": appPath,
            @"hidden": @(isHidden),
        };
    }
    return result;
}

static NSSet<NSString *> *sl_placeholder_bundle_ids(id ws) {
    NSMutableSet<NSString *> *set = [NSMutableSet set];
    if (ws && [ws respondsToSelector:@selector(placeholderApplications)]) {
        NSArray *phs = [ws placeholderApplications];
        for (id proxy in phs) {
            if ([proxy respondsToSelector:@selector(applicationIdentifier)]) {
                NSString *bid = [proxy applicationIdentifier];
                if ([bid isKindOfClass:[NSString class]] && bid.length > 0) [set addObject:bid];
            }
        }
    }
    if (ws && [ws respondsToSelector:@selector(allApplications)]) {
        NSArray *all = [ws allApplications];
        for (id proxy in all) {
            if ([proxy respondsToSelector:@selector(applicationIdentifier)] &&
                [proxy respondsToSelector:@selector(isPlaceholder)] &&
                [proxy isPlaceholder]) {
                NSString *bid = [proxy applicationIdentifier];
                if ([bid isKindOfClass:[NSString class]] && bid.length > 0) [set addObject:bid];
            }
        }
    }
    return set;
}

static NSDictionary<NSString *, id> *sl_all_proxies_by_id(id ws) {
    NSMutableDictionary<NSString *, id> *map = [NSMutableDictionary dictionary];
    NSArray *lists[2] = {nil, nil};
    if (ws && [ws respondsToSelector:@selector(allInstalledApplications)]) lists[0] = [ws allInstalledApplications];
    if (ws && [ws respondsToSelector:@selector(allApplications)]) lists[1] = [ws allApplications];
    for (int i = 0; i < 2; ++i) {
        for (id proxy in lists[i]) {
            if (![proxy respondsToSelector:@selector(applicationIdentifier)]) continue;
            NSString *bid = [proxy applicationIdentifier];
            if ([bid isKindOfClass:[NSString class]] && bid.length > 0 && !map[bid]) {
                map[bid] = proxy;
            }
        }
    }
    return map;
}

static BOOL sl_cancel_coordinator(NSString *bundleID, NSString **detailOut) {
    sl_ensure_core_frameworks();
    Class ixCls = objc_getClass("IXAppInstallCoordinator");
    SEL cancelSel = sel_registerName("cancelCoordinatorForAppWithBundleID:withReason:client:error:");
    Method cm = ixCls ? class_getClassMethod(ixCls, cancelSel) : NULL;
    if (!cm || method_getNumberOfArguments(cm) != 6) {
        if (detailOut) *detailOut = @"coordinator API unavailable";
        return NO;
    }
    char ret[16] = "", t2[16] = "", t3[16] = "", t4[16] = "", t5[16] = "";
    method_getReturnType(cm, ret, sizeof(ret));
    method_getArgumentType(cm, 2, t2, sizeof(t2));
    method_getArgumentType(cm, 3, t3, sizeof(t3));
    method_getArgumentType(cm, 4, t4, sizeof(t4));
    method_getArgumentType(cm, 5, t5, sizeof(t5));
    if (ret[0] != 'B' || t2[0] != '@' || t3[0] != '@' || !strchr("qQiI", t4[0]) || t5[0] != '^') {
        if (detailOut) *detailOut = @"coordinator ABI mismatch";
        return NO;
    }
    IMP imp = method_getImplementation(cm);
    NSError *reason = [NSError errorWithDomain:@"org.unixnu.sideloadd" code:1 userInfo:@{
        NSLocalizedDescriptionKey: @"Restoring staged system application"
    }];
    NSError *err = nil;
    BOOL ok = NO;
    if (t4[0] == 'q' || t4[0] == 'Q') {
        ok = ((BOOL (*)(id, SEL, id, id, NSUInteger, NSError **))imp)(ixCls, cancelSel, bundleID, reason, 1, &err);
    } else {
        ok = ((BOOL (*)(id, SEL, id, id, unsigned int, NSError **))imp)(ixCls, cancelSel, bundleID, reason, 1, &err);
    }
    if (detailOut) {
        *detailOut = ok ? @"coordinator canceled" : (err ? err.localizedDescription : @"no coordinator");
    }
    return ok;
}

static BOOL sl_uninstall_bundle(id ws, NSString *bundleID) {
    if (!ws) return NO;
    SEL sel = @selector(uninstallApplication:withOptions:);
    Method m = class_getInstanceMethod([ws class], sel);
    if (!m || method_getNumberOfArguments(m) != 4) return NO;
    char ret[16] = "", t2[16] = "", t3[16] = "";
    method_getReturnType(m, ret, sizeof(ret));
    method_getArgumentType(m, 2, t2, sizeof(t2));
    method_getArgumentType(m, 3, t3, sizeof(t3));
    if (ret[0] != 'B' || t2[0] != '@' || t3[0] != '@') return NO;
    IMP imp = method_getImplementation(m);
    return ((BOOL (*)(id, SEL, NSString *, NSDictionary *))imp)(ws, sel, bundleID, @{});
}

typedef int32_t (*sl_ls_register_url_fn)(CFURLRef inURL, Boolean inUpdate);

static BOOL sl_register_app_at_path(id ws, NSString *appPath, NSString **detailOut) {
    if (appPath.length == 0) {
        if (detailOut) *detailOut = @"empty path";
        return NO;
    }
    NSURL *url = [NSURL fileURLWithPath:appPath];
    if (ws) {
        SEL sel = @selector(registerApplication:);
        Method m = class_getInstanceMethod([ws class], sel);
        if (m && method_getNumberOfArguments(m) == 3) {
            char ret[16] = "", t2[16] = "";
            method_getReturnType(m, ret, sizeof(ret));
            method_getArgumentType(m, 2, t2, sizeof(t2));
            if (ret[0] == 'B' && t2[0] == '@') {
                IMP imp = method_getImplementation(m);
                BOOL ok = ((BOOL (*)(id, SEL, NSURL *))imp)(ws, sel, url);
                if (ok) {
                    if (detailOut) *detailOut = @"workspace registerApplication:";
                    return YES;
                }
            }
        }
    }
    sl_ls_register_url_fn regFn = (sl_ls_register_url_fn)dlsym(RTLD_DEFAULT, "LSRegisterURL");
    if (regFn) {
        int32_t st = regFn((__bridge CFURLRef)url, true);
        if (detailOut) *detailOut = [NSString stringWithFormat:@"LSRegisterURL=%d", (int)st];
        return st == 0;
    }
    if (detailOut) *detailOut = @"no registration API";
    return NO;
}

static NSDictionary *sl_repair_system_placeholders_locked(void) {
    id ws = sl_workspace();
    NSDictionary<NSString *, NSDictionary *> *builtin = sl_scan_applications_dir();
    NSSet<NSString *> *placeholders = sl_placeholder_bundle_ids(ws);

    NSMutableArray<NSString *> *targets = [NSMutableArray array];
    for (NSString *bid in placeholders) {
        if (builtin[bid]) [targets addObject:bid];
    }
    [targets sortUsingSelector:@selector(compare:)];

    NSMutableArray<NSDictionary *> *details = [NSMutableArray array];
    NSUInteger repaired = 0;
    NSUInteger registered = 0;

    for (NSString *bid in targets) {
        NSString *coordMsg = @"";
        BOOL coordOk = sl_cancel_coordinator(bid, &coordMsg);
        BOOL uninstOk = sl_uninstall_bundle(ws, bid);
        NSString *regMsg = @"";
        BOOL regOk = sl_register_app_at_path(ws, builtin[bid][@"path"], &regMsg);
        if (coordOk || uninstOk || regOk) repaired++;
        if (regOk) registered++;
        NSLog(@"[UniXNU Sideload] system placeholder repair %@: coord=%d (%@) uninstall=%d reg=%d (%@)",
              bid, (int)coordOk, coordMsg, (int)uninstOk, (int)regOk, regMsg);
        [details addObject:@{
            @"bundle_id": bid,
            @"coordinator_canceled": @(coordOk),
            @"coordinator_detail": coordMsg ?: @"",
            @"placeholder_uninstalled": @(uninstOk),
            @"reregistered": @(regOk),
            @"register_detail": regMsg ?: @"",
        }];
    }

    NSDictionary<NSString *, id> *afterProxies = sl_all_proxies_by_id(ws);
    NSSet<NSString *> *afterPh = sl_placeholder_bundle_ids(ws);
    NSArray<NSString *> *allKeys = [[builtin allKeys] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *bid in allKeys) {
        NSDictionary *info = builtin[bid];
        if ([info[@"hidden"] boolValue]) continue;
        if (!afterProxies[bid] && ![afterPh containsObject:bid]) {
            NSString *regMsg = @"";
            BOOL regOk = sl_register_app_at_path(ws, info[@"path"], &regMsg);
            if (regOk) registered++;
            NSLog(@"[UniXNU Sideload] system app register %@: reg=%d (%@)", bid, (int)regOk, regMsg);
            [details addObject:@{
                @"bundle_id": bid,
                @"coordinator_canceled": @NO,
                @"coordinator_detail": @"missing",
                @"placeholder_uninstalled": @NO,
                @"reregistered": @(regOk),
                @"register_detail": regMsg ?: @"",
            }];
        }
    }

    afterPh = sl_placeholder_bundle_ids(ws);
    NSMutableArray<NSString *> *remaining = [NSMutableArray array];
    for (NSString *bid in afterPh) {
        if (builtin[bid]) [remaining addObject:bid];
    }
    [remaining sortUsingSelector:@selector(compare:)];

    return @{
        @"ok": @(YES),
        @"found": @(targets.count),
        @"repaired": @(repaired),
        @"registered": @(registered),
        @"remaining_placeholders": remaining,
        @"details": details,
    };
}

static NSArray<NSDictionary *> *sl_list_system_apps_locked(void) {
    id ws = sl_workspace();
    NSDictionary<NSString *, NSDictionary *> *builtin = sl_scan_applications_dir();
    NSSet<NSString *> *placeholders = sl_placeholder_bundle_ids(ws);
    NSDictionary<NSString *, id> *proxies = sl_all_proxies_by_id(ws);

    NSMutableArray<NSDictionary *> *list = [NSMutableArray array];
    NSArray<NSString *> *keys = [[builtin allKeys] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *bid in keys) {
        NSDictionary *info = builtin[bid];
        id proxy = proxies[bid];
        BOOL isPh = [placeholders containsObject:bid];
        NSString *status = @"missing";
        if (isPh) {
            status = @"placeholder";
        } else if (proxy) {
            status = @"installed";
        }
        [list addObject:@{
            @"bundle_id": bid,
            @"name": info[@"name"] ?: bid,
            @"path": info[@"path"] ?: @"",
            @"status": status,
            @"hidden": info[@"hidden"] ?: @NO,
        }];
    }
    return list;
}

static NSArray<NSDictionary *> *sl_list_user_apps_locked(void) {
    id ws = sl_workspace();
    NSMutableArray<NSDictionary *> *list = [NSMutableArray array];
    if (!ws || ![ws respondsToSelector:@selector(allInstalledApplications)]) return list;
    for (id proxy in [ws allInstalledApplications]) {
        if (![proxy respondsToSelector:@selector(applicationIdentifier)]) continue;
        NSString *bid = [proxy applicationIdentifier];
        if (![bid isKindOfClass:[NSString class]] || bid.length == 0) continue;
        BOOL isPh = [proxy respondsToSelector:@selector(isPlaceholder)] ? [proxy isPlaceholder] : NO;
        if (isPh) continue;
        NSString *type = [proxy respondsToSelector:@selector(applicationType)] ? [proxy applicationType] : @"";
        if (![type isEqualToString:@"User"]) continue;
        NSString *name = [proxy respondsToSelector:@selector(localizedName)] ? [proxy localizedName] : bid;
        NSString *ver = [proxy respondsToSelector:@selector(shortVersionString)] ? [proxy shortVersionString] : @"";
        NSString *urlStr = @"";
        if ([proxy respondsToSelector:@selector(bundleURL)]) {
            NSURL *u = [proxy bundleURL];
            if (u.path) urlStr = u.path;
        }
        [list addObject:@{
            @"bundle_id": bid,
            @"name": name ?: bid,
            @"version": ver ?: @"",
            @"path": urlStr ?: @"",
        }];
    }
    [list sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        return [a[@"bundle_id"] compare:b[@"bundle_id"]];
    }];
    return list;
}

static NSArray<NSString *> *sl_device_ips(void) {
    NSMutableArray<NSString *> *ips = [NSMutableArray array];
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0) return ips;
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
        char buf[INET_ADDRSTRLEN] = "";
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
            NSString *ip = @(buf);
            if (![ip isEqualToString:@"127.0.0.1"]) [ips addObject:ip];
        }
    }
    freeifaddrs(ifaddr);
    return ips;
}

static NSDictionary *sl_run_appinst_locked(NSString *ipaPath, NSString *bundleID) {
    if (![NSFileManager.defaultManager isExecutableFileAtPath:kAppInstPath]) {
        return @{@"ok": @NO, @"exit_code": @127, @"output": @"missing /usr/libexec/unixnu-appinst"};
    }
    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        return @{@"ok": @NO, @"exit_code": @1, @"output": @"pipe() failed"};
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    const char *prog = kAppInstPath.fileSystemRepresentation;
    const char *pathArg = ipaPath.fileSystemRepresentation;
    const char *bidArg = bundleID.length > 0 ? bundleID.UTF8String : NULL;
    char *argv_two[3] = {(char *)prog, (char *)pathArg, NULL};
    char *argv_three[4] = {(char *)prog, (char *)bidArg, (char *)pathArg, NULL};

    pid_t pid = -1;
    int sp = posix_spawn(&pid, prog, &actions, NULL, bidArg ? argv_three : argv_two, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);

    if (sp != 0) {
        close(pipefd[0]);
        return @{
            @"ok": @NO,
            @"exit_code": @(sp),
            @"output": [NSString stringWithFormat:@"posix_spawn failed: %s", strerror(sp)],
        };
    }
    (void)sl_raise_jetsam_limit(pid, 256);

    NSMutableData *outData = [NSMutableData data];
    uint8_t buf[4096];
    BOOL timedOut = NO;
    NSTimeInterval deadline = NSDate.date.timeIntervalSince1970 + 300.0;

    for (;;) {
        NSTimeInterval rem = deadline - NSDate.date.timeIntervalSince1970;
        if (rem <= 0) {
            timedOut = YES;
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd = {.fd = pipefd[0], .events = POLLIN};
        int ms = (int)(rem * 1000.0);
        if (ms > 2000) ms = 2000;
        int pr = poll(&pfd, 1, ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                if (outData.length < 256 * 1024) {
                    [outData appendBytes:buf length:(NSUInteger)n];
                }
            } else if (n == 0) {
                break;
            } else if (errno != EINTR) {
                break;
            }
        }
    }
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = -1;
    if (timedOut) {
        code = 124;
    } else if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
    }

    NSString *outStr = [[NSString alloc] initWithData:outData encoding:NSUTF8StringEncoding];
    if (!outStr) outStr = @"";
    if (timedOut) outStr = [outStr stringByAppendingString:@"\n[unixnu-sideloadd] install timed out after 300s"];
    if (outStr.length == 0) {
        outStr = code == 0 ? @"Installation succeeded" : [NSString stringWithFormat:@"unixnu-appinst exited %d", code];
    }
    return @{
        @"ok": @(code == 0),
        @"exit_code": @(code),
        @"output": outStr,
    };
}

static NSDictionary *sl_ensure_self_app_locked(void) {
    if (![NSFileManager.defaultManager isReadableFileAtPath:kSelfAppIpaPath]) {
        gSelfAppLog = @"ipa missing";
        return @{@"ok": @NO, @"status": @"ipa_missing", @"path": kSelfAppIpaPath};
    }
    id ws = sl_workspace();
    NSDictionary<NSString *, id> *proxies = sl_all_proxies_by_id(ws);
    NSSet<NSString *> *phs = sl_placeholder_bundle_ids(ws);
    if (proxies[kSelfAppBundleID] && ![phs containsObject:kSelfAppBundleID]) {
        gSelfAppInstalled = YES;
        gSelfAppLog = @"installed";
        return @{@"ok": @YES, @"status": @"already_installed", @"bundle_id": kSelfAppBundleID};
    }
    if ([phs containsObject:kSelfAppBundleID]) {
        (void)sl_cancel_coordinator(kSelfAppBundleID, nil);
        (void)sl_uninstall_bundle(ws, kSelfAppBundleID);
    }
    NSDictionary *inst = sl_run_appinst_locked(kSelfAppIpaPath, kSelfAppBundleID);
    BOOL ok = [inst[@"ok"] boolValue];
    gSelfAppInstalled = ok;
    NSString *out = [inst[@"output"] isKindOfClass:[NSString class]] ? inst[@"output"] : @"";
    gSelfAppLog = ok ? @"installed" : [NSString stringWithFormat:@"code=%@ %@", inst[@"exit_code"], out];
    NSLog(@"[UniXNU Sideload] self-app (%@) install ok=%d: %@", kSelfAppBundleID, (int)ok, gSelfAppLog);
    return @{
        @"ok": @(ok),
        @"status": ok ? @"installed" : @"failed",
        @"bundle_id": kSelfAppBundleID,
        @"exit_code": inst[@"exit_code"] ?: @(-1),
        @"output": out,
    };
}

typedef CFMutableDictionaryRef (*sl_io_matching_fn)(const char *name);
typedef uint32_t (*sl_io_get_matching_fn)(uint32_t mainPort, CFDictionaryRef matching);
typedef int32_t (*sl_io_create_props_fn)(uint32_t entry, CFMutableDictionaryRef *properties, CFAllocatorRef allocator, uint32_t options);
typedef int32_t (*sl_io_release_fn)(uint32_t object);
typedef int32_t (*sl_io_open_fn)(uint32_t service, uint32_t task, uint32_t type, uint32_t *connect);
typedef int32_t (*sl_io_close_fn)(uint32_t connect);
typedef int32_t (*sl_io_call_fn)(uint32_t connect, uint32_t selector, const uint64_t *in, uint32_t inCnt,
                                 const void *inStruct, size_t inStructCnt, uint64_t *out, uint32_t *outCnt,
                                 void *outStruct, size_t *outStructCnt);
typedef int32_t (*sl_io_map64_fn)(uint32_t connect, uint32_t type, uint32_t task, uint64_t *addr, uint64_t *size, uint32_t options);
typedef int32_t (*sl_io_unmap64_fn)(uint32_t connect, uint32_t type, uint32_t task, uint64_t addr);

typedef struct {
    sl_io_matching_fn nameMatching;
    sl_io_get_matching_fn getMatching;
    sl_io_create_props_fn createProps;
    sl_io_release_fn releaseObj;
    sl_io_open_fn serviceOpen;
    sl_io_close_fn serviceClose;
    sl_io_call_fn callMethod;
    sl_io_map64_fn mapMem64;
    sl_io_unmap64_fn unmapMem64;
    bool ready;
} SlIoKit;

static const SlIoKit *sl_iokit(void) {
    static SlIoKit ik;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
        if (h) {
            ik.nameMatching = (sl_io_matching_fn)dlsym(h, "IOServiceNameMatching");
            ik.getMatching = (sl_io_get_matching_fn)dlsym(h, "IOServiceGetMatchingService");
            ik.createProps = (sl_io_create_props_fn)dlsym(h, "IORegistryEntryCreateCFProperties");
            ik.releaseObj = (sl_io_release_fn)dlsym(h, "IOObjectRelease");
            ik.serviceOpen = (sl_io_open_fn)dlsym(h, "IOServiceOpen");
            ik.serviceClose = (sl_io_close_fn)dlsym(h, "IOServiceClose");
            ik.callMethod = (sl_io_call_fn)dlsym(h, "IOConnectCallMethod");
            ik.mapMem64 = (sl_io_map64_fn)dlsym(h, "IOConnectMapMemory64");
            ik.unmapMem64 = (sl_io_unmap64_fn)dlsym(h, "IOConnectUnmapMemory64");
            ik.ready = (ik.nameMatching && ik.getMatching && ik.createProps && ik.releaseObj
                        && ik.serviceOpen && ik.serviceClose && ik.callMethod && ik.mapMem64 && ik.unmapMem64);
        }
    });
    return &ik;
}

static NSDictionary *sl_read_camera_probe(void) {
    const SlIoKit *ik = sl_iokit();
    if (!ik->nameMatching || !ik->getMatching || !ik->createProps || !ik->releaseObj) {
        return @{@"present": @NO, @"error": @"iokit_unavailable"};
    }
    CFMutableDictionaryRef match = ik->nameMatching("AstonCameraProbe");
    if (!match) return @{@"present": @NO};
    uint32_t svc = ik->getMatching(0u, match);
    if (!svc) return @{@"present": @NO};
    CFMutableDictionaryRef propsRef = NULL;
    int32_t kr = ik->createProps(svc, &propsRef, kCFAllocatorDefault, 0u);
    ik->releaseObj(svc);
    if (kr != 0 || !propsRef) {
        if (propsRef) CFRelease(propsRef);
        return @{@"present": @YES, @"error": @(kr)};
    }
    NSDictionary *rawProps = (__bridge_transfer NSDictionary *)propsRef;
    NSMutableDictionary *out = [NSMutableDictionary dictionaryWithObject:@YES forKey:@"present"];
    NSArray<NSString *> *keys = @[
        @"ProbeStage", @"ChipID", @"Attempts",
        @"TitanGDSCR", @"TitanCfgGDSCR", @"TitanGdscAfter",
        @"CameraAhbBefore", @"CameraAhbAfter",
        @"CameraXoBefore", @"CameraXoAfter",
        @"Mclk2Branch", @"RpmhVotes", @"Mm0Mm1Before",
        @"CciHwVersion", @"AxiClks", @"CleanupComplete",
        @"Pll0Ok", @"NativeCciId", @"CciResult", @"CciIrq", @"SmmuOk", @"Csiphy2Ver",
        @"PreviewBufferResult", @"BufferCapacity",
        @"TpgFrames", @"TpgNonZero", @"TpgHash", @"ServiceState",
    ];
    for (NSString *k in keys) {
        id v = rawProps[k];
        if ([v isKindOfClass:[NSNumber class]] || [v isKindOfClass:[NSString class]]) {
            if ([k isEqualToString:@"PreviewBufferResult"] && [v isKindOfClass:[NSNumber class]]) {
                out[k] = @((int32_t)[v unsignedIntValue]);
            } else {
                out[k] = v;
            }
        }
    }
    return out;
}

static NSString *const kCamDir = @"/private/var/mobile/Library/AstonCamera";
static NSString *const kCamTablePath = @"/private/var/mobile/Library/AstonCamera/imx890-preview.json";
static uint32_t gCamConn = 0;
static uint64_t gCamMapAddr[2] = {0, 0};
static uint64_t gCamMapSize[2] = {0, 0};
static uint32_t gCamModeActive = ASTON_CAM_MODE_TPG;
static NSDictionary *gCamTables[ASTON_CAM_MODE_COUNT];

static NSString *sl_cam_name(uint32_t mode) {
    switch (mode) {
        case ASTON_CAM_MODE_TPG: return @"tpg";
        case ASTON_CAM_MODE_IMX890: return @"imx890";
        case ASTON_CAM_MODE_S5K3P9: return @"s5k3p9";
        case ASTON_CAM_MODE_IMX355: return @"imx355";
        default: return nil;
    }
}

static uint32_t sl_cam_mode(NSString *name) {
    for (uint32_t i = 0; i < ASTON_CAM_MODE_COUNT; ++i)
        if ([sl_cam_name(i) isEqual:name]) return i;
    return ASTON_CAM_MODE_COUNT;
}

static NSString *sl_cam_path(uint32_t mode) {
    if (mode == ASTON_CAM_MODE_IMX890) return kCamTablePath;
    return [kCamDir stringByAppendingPathComponent:[sl_cam_name(mode) stringByAppendingString:@"-preview.json"]];
}

// Only accept the exact decoded PJE110 table. A mislabeled JSON file can
// otherwise program a different RAW geometry than the VFE buffer layout.
static BOOL sl_cam_matches(NSData *data, uint32_t mode) {
    static const char *const digests[] = {
        NULL,
        "4fc07af97494dea565c4d5b861b9ada972ee5c3dacd92c1ffce30a61e2ebb45c",
        "fd925856d2ad74d4c2d9c3eee670c9cfc1029e39e7990db44db448b6a47dfd16",
        "34b647d782ea40c6fa990f9a21fb44a520bd7e7c5ee4b02984644b1a0d2a0d59",
    };
    if (mode == 0 || mode >= ASTON_CAM_MODE_COUNT || !data.length || data.length > (1u << 20)) return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        if (digests[mode][2*i] != hex[digest[i] >> 4] ||
            digests[mode][2*i+1] != hex[digest[i] & 15]) return NO;
    }
    return YES;
}

static void sl_cam_unmap_locked(void) {
    const SlIoKit *ik = sl_iokit();
    for (uint32_t i = 0; i < 2; ++i) {
        if (gCamConn && gCamMapAddr[i] && ik->unmapMem64) {
            (void)ik->unmapMem64(gCamConn, i, mach_task_self(), gCamMapAddr[i]);
        }
        gCamMapAddr[i] = 0;
        gCamMapSize[i] = 0;
    }
}

static void sl_cam_close_locked(void) {
    const SlIoKit *ik = sl_iokit();
    sl_cam_unmap_locked();
    if (gCamConn && ik->serviceClose) {
        (void)ik->serviceClose(gCamConn);
    }
    gCamConn = 0;
    gCamModeActive = ASTON_CAM_MODE_TPG;
}

static int32_t sl_cam_ensure_open_locked(void) {
    if (gCamConn) return 0;
    const SlIoKit *ik = sl_iokit();
    if (!ik->ready) return -1;
    CFMutableDictionaryRef match = ik->nameMatching(ASTON_CAMERA_SERVICE_NAME);
    if (!match) return -2;
    uint32_t svc = ik->getMatching(0u, match);
    if (!svc) return -3;
    uint32_t conn = 0;
    int32_t kr = ik->serviceOpen(svc, mach_task_self(), 0u, &conn);
    ik->releaseObj(svc);
    if (kr != 0 || !conn) return kr ? kr : -4;
    gCamConn = conn;
    return 0;
}

static int32_t sl_cam_get_status_locked(AstonCamStatus *out) {
    memset(out, 0, sizeof(*out));
    int32_t openRc = sl_cam_ensure_open_locked();
    if (openRc != 0) return openRc;
    const SlIoKit *ik = sl_iokit();
    size_t outSz = sizeof(*out);
    return ik->callMethod(gCamConn, ASTON_CAM_SEL_GET_STATUS, NULL, 0, NULL, 0, NULL, NULL, out, &outSz);
}

static int32_t sl_cam_map_locked(void) {
    const SlIoKit *ik = sl_iokit();
    sl_cam_unmap_locked();
    for (uint32_t i = 0; i < 2; ++i) {
        uint64_t addr = 0, sz = 0;
        int32_t kr = ik->mapMem64(gCamConn, i, mach_task_self(), &addr, &sz, 1u /* kIOMapAnywhere */);
        if (kr != 0 || !addr || !sz) {
            sl_cam_unmap_locked();
            return kr ? kr : -12;
        }
        gCamMapAddr[i] = addr;
        gCamMapSize[i] = sz;
    }
    return 0;
}

static NSDictionary *sl_reboot_reason_locked(uint32_t action) {
    int32_t openRc = sl_cam_ensure_open_locked();
    if (openRc != 0) {
        return @{@"ok": @NO, @"step": @"open", @"kr": @(openRc)};
    }
    const SlIoKit *ik = sl_iokit();
    uint64_t in[2] = {ASTON_REBOOT_MAGIC, (uint64_t)action};
    uint64_t out[2] = {0, 0};
    uint32_t outCnt = 2;
    int32_t kr = ik->callMethod(gCamConn, ASTON_CAM_SEL_REBOOT_REASON, in, 2, NULL, 0, out, &outCnt, NULL, NULL);
    if (kr != 0 || outCnt < 2) {
        return @{@"ok": @NO, @"step": @"call", @"kr": @(kr), @"out_cnt": @(outCnt)};
    }
    int64_t rc = (int64_t)out[0];
    uint64_t info = out[1];
    uint32_t before = (uint32_t)(info & 0xffu);
    uint32_t after = (uint32_t)((info >> 8) & 0xffu);
    uint32_t apidRaw = (uint32_t)((info >> 16) & 0xffffu);
    int32_t apid = apidRaw == 0xffffu ? -1 : (int32_t)apidRaw;
    uint32_t ownerRaw = (uint32_t)((info >> 32) & 0xffu);
    int32_t owner = ownerRaw == 0xffu ? -1 : (int32_t)ownerRaw;
    BOOL writable = ((info >> 40) & 0xffu) != 0;
    BOOL armed = (after & 0xfeu) == 0x04u;
    return @{
        @"ok": @(rc == 0),
        @"rc": @(rc),
        @"action": @(action),
        @"before": @(before),
        @"after": @(after),
        @"apid": @(apid),
        @"owner": @(owner),
        @"writable": @(writable),
        @"armed": @(armed),
    };
}

static NSDictionary *sl_cam_load_table_locked(uint32_t mode) {
    if (!mode || mode >= ASTON_CAM_MODE_COUNT) return nil;
    if (!gCamTables[mode]) {
        NSData *data = [NSData dataWithContentsOfFile:sl_cam_path(mode)];
        if (!sl_cam_matches(data, mode)) return nil;
        gCamTables[mode] = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    }
    return gCamTables[mode];
}

static int32_t sl_cam_send_writes_locked(NSArray *items) {
    const SlIoKit *ik = sl_iokit();
    if (!gCamConn || !ik->ready) return -19;
    NSUInteger total = items.count;
    AstonCamRegWrite batch[ASTON_CAM_MAX_BATCH];
    NSUInteger idx = 0;
    while (idx < total) {
        uint32_t n = 0;
        while (idx < total && n < ASTON_CAM_MAX_BATCH) {
            NSDictionary *d = items[idx++];
            if (![d isKindOfClass:[NSDictionary class]]) return -22;
            uint32_t reg = [d[@"register"] unsignedIntValue];
            uint32_t val = [d[@"value"] unsignedIntValue];
            uint32_t vb = [d[@"value_bytes"] unsignedIntValue];
            uint32_t dly = [d[@"delay_us"] unsignedIntValue];
            if (vb != 1 && vb != 2) return -22;
            batch[n].reg = (uint16_t)(reg & 0xffffu);
            batch[n].val = (uint16_t)(val & 0xffffu);
            batch[n].value_bytes = (uint8_t)vb;
            batch[n].reserved = 0;
            batch[n].delay_us = (uint16_t)(dly > 65535u ? 65535u : dly);
            n++;
        }
        if (n > 0) {
            int32_t kr = ik->callMethod(gCamConn, ASTON_CAM_SEL_CCI_WRITE_BATCH, NULL, 0,
                                        batch, (size_t)n * sizeof(AstonCamRegWrite),
                                        NULL, NULL, NULL, NULL);
            if (kr != 0) return kr;
        }
    }
    return 0;
}

static NSDictionary *sl_cam_status_dict(const AstonCamStatus *st) {
    return @{
        @"stage": @(st->stage),
        @"chip_id": @(st->chip_id),
        @"native_cci_id": @(st->native_cci_id),
        @"cci_ver": @(st->cci_ver),
        @"pll0_ok": @(st->pll0_ok),
        @"smmu_ok": @(st->smmu_ok),
        @"tpg_frames": @(st->tpg_frames),
        @"tpg_nonzero": @(st->tpg_nonzero),
        @"tpg_hash": @(st->tpg_hash),
        @"csiphy2_ver": @(st->csiphy2_ver),
        @"stream_active": @(st->stream_active),
        @"stream_mode": @(st->stream_mode),
        @"frames_captured": @(st->frames_captured),
        @"last_err": @((int32_t)st->last_err),
        @"frame_hash": @(st->frame_hash),
        @"csid_irq_last": @(st->csid_irq_last),
        @"width": @(st->width),
        @"height": @(st->height),
        @"stride": @(st->stride),
        @"frame_bytes": @(st->frame_bytes),
    };
}

static const uint8_t *sl_srgb_lut(void) {
    static uint8_t lut[1024];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        for (int i = 0; i < 1024; ++i) {
            double v = (double)i / 1023.0;
            double g = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
            int q = (int)(g * 255.0 + 0.5);
            if (q < 0) q = 0;
            if (q > 255) q = 255;
            lut[i] = (uint8_t)q;
        }
    });
    return lut;
}

static NSData *sl_render_raw10(const uint8_t *raw, uint32_t w, uint32_t h, uint32_t stride,
                               unsigned mode, uint32_t bayerOrder) {
    if (!raw || w < 8 || h < 8 || (w & 3u) || stride < (w * 5u) / 4u) return nil;
    // Fast 4x4 Bayer quad binning for >= 1920px, or 2x2 binning for smaller frames (TPG)
    uint32_t step = (w >= 1920u) ? 4u : 2u;
    uint32_t outW = w / step;
    uint32_t outH = h / step;
    size_t rgbaLen = (size_t)outW * (size_t)outH * 4u;
    uint16_t *rgbTmp = (uint16_t *)malloc((size_t)outW * (size_t)outH * 3u * sizeof(uint16_t));
    uint8_t *rgba = (uint8_t *)malloc(rgbaLen);
    if (!rgbTmp || !rgba) {
        free(rgbTmp);
        free(rgba);
        return nil;
    }

    uint64_t sumR = 0, sumG = 0, sumB = 0;
    for (uint32_t oy = 0; oy < outH; ++oy) {
        uint32_t y0 = oy * step;
        for (uint32_t ox = 0; ox < outW; ++ox) {
            uint32_t x0 = ox * step;
            uint32_t c00 = 0, c01 = 0, c10 = 0, c11 = 0;
            uint32_t cells = (step == 4u) ? 4u : 1u;
            for (uint32_t dy = 0; dy < step; dy += 2u) {
                const uint8_t *r0 = raw + (size_t)(y0 + dy) * stride;
                const uint8_t *r1 = raw + (size_t)(y0 + dy + 1u) * stride;
                for (uint32_t dx = 0; dx < step; dx += 2u) {
                    c00 += aston_raw10_pixel(r0, x0 + dx);
                    c01 += aston_raw10_pixel(r0, x0 + dx + 1u);
                    c10 += aston_raw10_pixel(r1, x0 + dx);
                    c11 += aston_raw10_pixel(r1, x0 + dx + 1u);
                }
            }
            c00 /= cells; c01 /= cells; c10 /= cells; c11 /= cells;
            AstonCameraRGB color = aston_camera_rgb(bayerOrder, c00, c01, c10, c11);
            // Remove the sensor pedestal before computing white balance. The
            // test pattern already spans the full 10-bit range.
            BOOL sensor = mode != ASTON_CAM_MODE_TPG;
            unsigned r = sensor ? aston_camera_linear(color.r) : color.r;
            unsigned g = sensor ? aston_camera_linear(color.g) : color.g;
            unsigned b = sensor ? aston_camera_linear(color.b) : color.b;
            size_t pi = aston_camera_pixel_index(mode, (size_t)oy * outW + ox,
                                                 (size_t)outW * outH) * 3u;
            rgbTmp[pi + 0] = (uint16_t)r;
            rgbTmp[pi + 1] = (uint16_t)g;
            rgbTmp[pi + 2] = (uint16_t)b;
            sumR += r; sumG += g; sumB += b;
        }
    }

    // Gentle grey-world AWB bounded to [0.5, 2.5]
    double gainR = 1.0, gainB = 1.0;
    if (sumR > 0 && sumG > 0 && sumB > 0) {
        gainR = (double)sumG / (double)sumR;
        gainB = (double)sumG / (double)sumB;
        if (gainR < 0.5) gainR = 0.5;
        if (gainR > 2.5) gainR = 2.5;
        if (gainB < 0.5) gainB = 0.5;
        if (gainB > 2.5) gainB = 2.5;
    }

    double scale = mode == ASTON_CAM_MODE_TPG ? 1.0 : 1023.0 / (1023 - 64);
    gainR *= scale;
    gainB *= scale;
    const uint8_t *lut = sl_srgb_lut();
    size_t count = (size_t)outW * (size_t)outH;
    for (size_t i = 0; i < count; ++i) {
        int r = (int)((double)rgbTmp[i * 3u + 0] * gainR);
        int g = (int)(rgbTmp[i * 3u + 1] * scale);
        int b = (int)((double)rgbTmp[i * 3u + 2] * gainB);
        if (r > 1023) r = 1023;
        if (g > 1023) g = 1023;
        if (b > 1023) b = 1023;
        rgba[i * 4u] = lut[r];
        rgba[i * 4u + 1] = lut[g];
        rgba[i * 4u + 2] = lut[b];
        rgba[i * 4u + 3] = 255u;
    }
    free(rgbTmp);

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba, outW, outH, 8, (size_t)outW * 4u, cs,
                                             (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGImageRef cgImg = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
    if (ctx) CGContextRelease(ctx);
    if (cs) CGColorSpaceRelease(cs);
    free(rgba);
    if (!cgImg) return nil;

    NSMutableData *jpg = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)jpg,
                                                               (__bridge CFStringRef)@"public.jpeg", 1, NULL);
    if (dst) {
        NSDictionary *opts = @{(__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @0.85};
        CGImageDestinationAddImage(dst, cgImg, (__bridge CFDictionaryRef)opts);
        if (!CGImageDestinationFinalize(dst)) jpg = nil;
        CFRelease(dst);
    } else {
        jpg = nil;
    }
    CGImageRelease(cgImg);
    return jpg;
}

// gOpQueue owns the single physical stream for the UI and the CMIO provider.
static BOOL gNativeOwner;
static unsigned gNativeRestarts;
static int32_t gNativeGrabError;
static AstonPreviewGains gPreviewGains;
static unsigned gPreviewFrames, gFrontLines;
static int32_t gFrontWriteError;
static AstonCamFocus gWideLens;
static AstonAutoFocus gWideAF;

// Only the CMIO owner asks for focus, after a successful RAW10 grab.
// The operation takes an absolute code, never a caller-supplied bus address.
static void sl_cam_focus_locked(const uint8_t *y, unsigned w, unsigned h) {
    if (gWideLens.error) return;
    uint64_t target = 0;
    if (gWideLens.position) {
        AstonFocusMeasure m = aston_focus_measure(y, w, h);
        target = aston_focus_update(&gWideAF, &gWideLens, &m);
        if (!target) return;
    }
    AstonCamFocus reply = {0};
    size_t length = sizeof(reply);
    int32_t rc = sl_iokit()->callMethod(gCamConn, ASTON_CAM_SEL_FOCUS, &target, 1,
                                        NULL, 0, NULL, NULL, &reply, &length);
    if (rc || length != sizeof(reply) || reply.error || !reply.position ||
        (target && reply.position != target)) {
        gWideLens.error = rc ? rc : (reply.error ? reply.error : -5);
        return;
    }
    gWideLens = reply;
    if (!target) gWideAF.skip = 1;
}

static NSDictionary *sl_cam_start_locked(uint32_t camMode, BOOL resumingNativeStream) {
    if (gNativeOwner != resumingNativeStream || gCamMapAddr[0]) return @{@"ok": @NO, @"step": @"busy"};
    NSString *modeStr = sl_cam_name(camMode);
    const SlIoKit *ik = sl_iokit();
    int32_t rc = sl_cam_ensure_open_locked();
    if (rc != 0) {
        return @{@"ok": @NO, @"step": @"open", @"rc": @(rc)};
    }
    NSDictionary *tbl = nil;
    if (camMode != ASTON_CAM_MODE_TPG) {
        tbl = sl_cam_load_table_locked(camMode);
        if (!tbl) {
            return @{@"ok": @NO, @"step": @"table", @"error": [modeStr stringByAppendingString:@"-preview.json missing or invalid"]};
        }
    }
    AstonCamStatus st = {0};
    size_t outSz = sizeof(st);
    uint64_t modeArg = camMode;
    rc = ik->callMethod(gCamConn, ASTON_CAM_SEL_POWER_ON, &modeArg, 1, NULL, 0, NULL, NULL, &st, &outSz);
    if (rc != 0) {
        (void)sl_cam_get_status_locked(&st);
        return @{@"ok": @NO, @"step": @"power_on", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
    }
    if (camMode != ASTON_CAM_MODE_TPG) {
        NSDictionary *writes = tbl[@"writes"];
        rc = sl_cam_send_writes_locked(writes[@"initialize"]);
        if (rc != 0) {
            (void)sl_cam_get_status_locked(&st);
            sl_cam_close_locked();
            return @{@"ok": @NO, @"step": @"initialize", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
        }
        rc = sl_cam_send_writes_locked(writes[@"preview_mode"]);
        if (rc != 0) {
            (void)sl_cam_get_status_locked(&st);
            sl_cam_close_locked();
            return @{@"ok": @NO, @"step": @"preview_mode", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
        }
    }
    AstonCamStartReq req = {0};
    if (!aston_cam_layout(camMode, &req)) {
        sl_cam_close_locked();
        return @{@"ok": @NO, @"step": @"layout"};
    }
    outSz = sizeof(st);
    rc = ik->callMethod(gCamConn, ASTON_CAM_SEL_START_STREAM, NULL, 0, &req, sizeof(req), NULL, NULL, &st, &outSz);
    if (rc != 0) {
        (void)sl_cam_get_status_locked(&st);
        sl_cam_close_locked();
        return @{@"ok": @NO, @"step": @"start_stream", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
    }
    rc = sl_cam_map_locked();
    if (rc != 0) {
        sl_cam_close_locked();
        return @{@"ok": @NO, @"step": @"map", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
    }
    if (camMode != ASTON_CAM_MODE_TPG) {
        rc = sl_cam_send_writes_locked(tbl[@"writes"][@"stream_on"]);
        if (rc != 0) {
            (void)sl_cam_get_status_locked(&st);
            sl_cam_close_locked();
            return @{@"ok": @NO, @"step": @"stream_on", @"rc": @(rc), @"status": sl_cam_status_dict(&st)};
        }
    }
    gCamModeActive = camMode;
    gPreviewGains = (AstonPreviewGains){0};
    gPreviewFrames = 0;
    gFrontLines = camMode == ASTON_CAM_MODE_S5K3P9 ? AstonFrontInitial : 0;
    gFrontWriteError = 0;
    gWideLens = (AstonCamFocus){0};
    gWideAF = (AstonAutoFocus){0};
    return @{@"ok": @YES, @"mode": modeStr, @"status": sl_cam_status_dict(&st)};
}

static NSDictionary *sl_cam_stop_locked(void) {
    const SlIoKit *ik = sl_iokit();
    AstonCamStatus st = {0};
    if (gCamConn && ik->ready) {
        if (gCamModeActive != ASTON_CAM_MODE_TPG) {
            NSDictionary *tbl = sl_cam_load_table_locked(gCamModeActive);
            if (tbl) (void)sl_cam_send_writes_locked(tbl[@"writes"][@"stream_off"]);
        }
        size_t outSz = sizeof(st);
        (void)ik->callMethod(gCamConn, ASTON_CAM_SEL_STOP_STREAM, NULL, 0, NULL, 0, NULL, NULL, &st, &outSz);
    }
    sl_cam_close_locked();
    return @{@"ok": @YES, @"status": sl_cam_status_dict(&st)};
}

// Called on gOpQueue with the same physical stream held for the whole
// conversion. No pointer to a mapped buffer escapes dispatch_apply.
static void sl_cam_preview_locked(const uint8_t *raw, const AstonCamStartReq *req, BOOL videoRange,
                                  uint8_t *dst, uint32_t sensorID) {
    AstonPreviewLUT lut;
    unsigned green = aston_preview_lut(raw, req, sl_srgb_lut(), &gPreviewGains, &lut);
    const AstonPreviewLUT *tables = &lut;
    unsigned pairs = req->height / 4u;
    dispatch_apply(4, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        aston_preview_rows(raw, req, tables, videoRange, dst, (unsigned)i * pairs / 4u,
                           ((unsigned)i + 1u) * pairs / 4u);
    });
    // The digest-pinned S5K3P9 preview table sets 0x0340 to 3008 and
    // 0x0202 to 256. Only change coarse integration on that exact sensor.
    // Wait for exposure to settle and stop writing after a CCI error.
    ++gPreviewFrames;
    if (req->mode == ASTON_CAM_MODE_IMX890 && sensorID == 0x0890 && gNativeOwner) {
        sl_cam_focus_locked(dst, req->width / 2u, req->height / 2u);
    }
    if (req->mode == ASTON_CAM_MODE_S5K3P9 && sensorID == 0x3109 &&
        (gPreviewFrames % 4u) == 2 && !gFrontWriteError) {
        unsigned next = aston_front_lines(gFrontLines, green);
        if (next != gFrontLines) {
            gFrontWriteError = sl_cam_send_writes_locked(@[
                @{@"register":@0x0202, @"value":@(next), @"value_bytes":@2, @"delay_us":@0}
            ]);
            if (!gFrontWriteError) gFrontLines = next;
        }
    }
}

static NSData *sl_cam_frame_locked(uint32_t bayerOrder, NSMutableData *preview, BOOL videoRange,
                                   AstonCamFrameInfo *fi, int32_t *errRc) {
    const SlIoKit *ik = sl_iokit();
    if (!gCamConn || !gCamMapAddr[0] || !gCamMapAddr[1] || !ik->ready) {
        *errRc = -19;
        return nil;
    }
    AstonCamStatus st = {0};
    if (sl_cam_get_status_locked(&st) != 0 || !st.stream_active) {
        *errRc = -19;
        return nil;
    }
    uint64_t timeoutArg = 1200u;
    size_t outSz = sizeof(*fi);
    *errRc = ik->callMethod(gCamConn, ASTON_CAM_SEL_GRAB_FRAME, &timeoutArg, 1, NULL, 0, NULL, NULL, fi, &outSz);
    if (*errRc != 0) return nil;
    if (outSz != sizeof(*fi) || fi->buf_idx > 1) {
        *errRc = -22;
        return nil;
    }
    uint32_t idx = fi->buf_idx;
    if (fi->bytes > gCamMapSize[idx]) {
        *errRc = -28;
        return nil;
    }
    AstonCamStartReq req;
    if (!aston_cam_layout(st.stream_mode, &req) || req.mode != gCamModeActive ||
        st.width != req.width || st.height != req.height || st.stride != req.stride ||
        st.frame_bytes != req.frame_bytes || fi->bytes != req.frame_bytes) {
        *errRc = -22;
        return nil;
    }
    if (preview) {
        size_t w, h;
        if (!gNativeOwner || !aston_preview_size(req.mode, &w, &h) || preview.length != w * h * 3u / 2u) {
            *errRc = -22;
            return nil;
        }
        sl_cam_preview_locked((const uint8_t *)(uintptr_t)gCamMapAddr[idx], &req, videoRange,
                              preview.mutableBytes, st.native_cci_id);
        return preview;
    }
    if (bayerOrder == UINT32_MAX) bayerOrder = aston_camera_bayer(st.stream_mode);
    NSData *jpg = sl_render_raw10((const uint8_t *)(uintptr_t)gCamMapAddr[idx], st.width, st.height,
                                  st.stride, st.stream_mode, bayerOrder);
    if (!jpg) *errRc = -12;
    return jpg;
}

// Root-only local socket. A connection owns one lens until EOF or timeout.
// No image data is sent over the network on behalf of a system client.
static void sl_cam_serve_provider(int fd) {
    uint8_t mode = 0;
    uid_t uid;
    gid_t gid;
    aston_pipe_timeout(fd);
    if (getpeereid(fd, &uid, &gid) || uid != 0 || read(fd, &mode, 1) != 1 ||
        mode == 0 || mode >= ASTON_CAM_MODE_COUNT) return;
    size_t w, h;
    if (!aston_preview_size(mode, &w, &h)) return;
    NSMutableData *preview = [NSMutableData dataWithLength:w * h * 3u / 2u];
    if (!preview) return;
    __block BOOL started = NO;
    dispatch_sync(gOpQueue, ^{
        started = [sl_cam_start_locked(mode, NO)[@"ok"] boolValue];
        if (started) {
            gNativeOwner = YES;
            gNativeRestarts = 0;
            gNativeGrabError = 0;
        }
    });
    if (!started) return;
    uint8_t cmd;
    __block unsigned cooldown = 0;
    if (sl_write_all(fd, &mode, 1)) {
        while (read(fd, &cmd, 1) == 1 && (cmd == ASTON_FRAME_FULL_NV12 || cmd == ASTON_FRAME_VIDEO_NV12)) {
            BOOL videoRange = cmd == ASTON_FRAME_VIDEO_NV12;
            @autoreleasepool {
                __block NSData *frame;
                dispatch_sync(gOpQueue, ^{
                    AstonCamFrameInfo fi = {0};
                    int32_t rc = 0;
                    frame = sl_cam_frame_locked(UINT32_MAX, preview, videoRange, &fi, &rc);
                    if (frame.length) return;
                    gNativeGrabError = rc;
                    if (!gNativeOwner || gCamModeActive != mode || !aston_camera_can_retry(fd, rc, cooldown)) return;

                    // Keep ownership throughout this single serial queue operation.
                    // Never submit the old buffer, even if the new stream fails.
                    (void)sl_cam_stop_locked();
                    if (!aston_camera_peer_waiting(fd)) return;
                    ++gNativeRestarts;
                    cooldown = ASTON_CAMERA_RECOVERY_INTERVAL;
                    BOOL resumed = [sl_cam_start_locked(mode, YES)[@"ok"] boolValue];
                    if (!resumed || !aston_camera_peer_waiting(fd)) return;
                    AstonCamFrameInfo fresh = {0};
                    frame = sl_cam_frame_locked(UINT32_MAX, preview, videoRange, &fresh, &rc);
                    if (!frame.length) gNativeGrabError = rc;
                });
                if (!frame.length || !sl_write_all(fd, frame.bytes, frame.length)) break;
                if (cooldown) --cooldown;
            }
        }
    }
    dispatch_sync(gOpQueue, ^{
        (void)sl_cam_stop_locked();
        gNativeOwner = NO;
    });
}

static void sl_cam_listen(void) {
    struct sockaddr_un addr = aston_pipe_addr();
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return;
    unlink(addr.sun_path);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(addr.sun_path, 0600) != 0 || listen(sock, 2) != 0) {
        close(sock);
        return;
    }
    dispatch_async(gNetQueue, ^{
        for (;;) {
            int fd = accept(sock, NULL, NULL);
            if (fd < 0) {
                if (errno == EINTR) continue;
                break;
            }
            @autoreleasepool { sl_cam_serve_provider(fd); }
            close(fd);
        }
        close(sock);
    });
}

static NSDictionary *sl_cam_report(NSString *path) {
    NSData *data = [NSData dataWithContentsOfFile:path];
    id obj = data.length && data.length < 4096 ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    return [obj isKindOfClass:NSDictionary.class] ? obj : @{};
}

static NSData *sl_read_exact_body(int fd, const SideloadHttpHeader *hdr, const char *initial, size_t initialLen, size_t maxBytes) {
    if (!hdr->has_content_length || hdr->content_length == 0 || hdr->content_length > maxBytes) return nil;
    size_t total = (size_t)hdr->content_length;
    NSMutableData *buf = [NSMutableData dataWithLength:total];
    uint8_t *dst = (uint8_t *)buf.mutableBytes;
    size_t have = initialLen < total ? initialLen : total;
    if (have > 0) memcpy(dst, initial, have);
    while (have < total) {
        ssize_t n = sl_socket_read(&fd, dst + have, total - have);
        if (n <= 0) return nil;
        have += (size_t)n;
    }
    return buf;
}

static void sl_handle_client(int fd) {
    struct timeval tv = {.tv_sec = 120, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char hdrBuf[SIDELOAD_MAX_HEADER_BYTES];
    size_t hdrLen = 0;
    SideloadHttpHeader hdr;
    size_t bodyOff = 0;
    int parsed = 0;

    while (hdrLen < sizeof(hdrBuf)) {
        ssize_t n = sl_socket_read(&fd, hdrBuf + hdrLen, sizeof(hdrBuf) - hdrLen);
        if (n <= 0) {
            close(fd);
            return;
        }
        hdrLen += (size_t)n;
        parsed = sideload_parse_http_header(hdrBuf, hdrLen, &hdr, &bodyOff);
        if (parsed != 0) break;
    }

    if (parsed <= 0) {
        sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"malformed HTTP header"});
        close(fd);
        return;
    }

    if (strncmp(hdr.path, "/api/camera/", 12) == 0 || strncmp(hdr.path, "/api/system/", 12) == 0) {
        struct sockaddr_in peer = {0};
        socklen_t length = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &length) != 0 ||
            peer.sin_family != AF_INET || ntohl(peer.sin_addr.s_addr) != INADDR_LOOPBACK) {
            sl_send_json_obj(fd, 403, "Forbidden", @{@"ok": @NO, @"error": @"Loopback access required"});
            close(fd);
            return;
        }
    }

    if (strcmp(hdr.method, "OPTIONS") == 0) {
        sl_send_response(fd, 204, "No Content", "text/plain; charset=utf-8", "", 0);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/") == 0) {
        const char *html = sideload_index_html();
        sl_send_response(fd, 200, "OK", "text/html; charset=utf-8", html, strlen(html));
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/status") == 0) {
        __block NSDictionary *payload = nil;
        dispatch_sync(gOpQueue, ^{
            id ws = sl_workspace();
            NSDictionary *builtin = sl_scan_applications_dir();
            NSSet *phs = sl_placeholder_bundle_ids(ws);
            NSUInteger stuck = 0;
            for (NSString *bid in phs) {
                if (builtin[bid]) stuck++;
            }
            NSArray *userApps = sl_list_user_apps_locked();
            payload = @{
                @"ok": @YES,
                @"port": @(gListenPort),
                @"ips": sl_device_ips(),
                @"appinst_ok": @([NSFileManager.defaultManager isExecutableFileAtPath:kAppInstPath]),
                @"builtin_apps": @(builtin.count),
                @"stuck_placeholders": @(stuck),
                @"user_apps": @(userApps.count),
                @"jetsam_rc": @(gJetsamRc),
                @"self_app_installed": @(gSelfAppInstalled),
                @"self_app_log": gSelfAppLog ?: @"",
                @"camera_probe": sl_read_camera_probe(),
            };
        });
        sl_send_json_obj(fd, 200, "OK", payload);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/apps") == 0) {
        __block NSArray *apps = nil;
        dispatch_sync(gOpQueue, ^{
            apps = sl_list_user_apps_locked();
        });
        sl_send_json_obj(fd, 200, "OK", @{@"ok": @YES, @"apps": apps ?: @[]});
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/system-apps") == 0) {
        __block NSArray *apps = nil;
        dispatch_sync(gOpQueue, ^{
            apps = sl_list_system_apps_locked();
        });
        sl_send_json_obj(fd, 200, "OK", @{@"ok": @YES, @"apps": apps ?: @[]});
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/system-apps/repair") == 0) {
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = sl_repair_system_placeholders_locked();
        });
        sl_send_json_obj(fd, 200, "OK", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/self-app/install") == 0) {
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = sl_ensure_self_app_locked();
        });
        sl_send_json_obj(fd, [res[@"ok"] boolValue] ? 200 : 500,
                         [res[@"ok"] boolValue] ? "OK" : "Internal Server Error", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/uninstall") == 0) {
        char bidBuf[260] = "";
        if (!sideload_extract_query_param(hdr.query, "bundle_id", bidBuf, sizeof(bidBuf)) ||
            !sideload_valid_bundle_id(bidBuf)) {
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid bundle_id"});
            close(fd);
            return;
        }
        NSString *bid = @(bidBuf);
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            id ws = sl_workspace();
            NSDictionary *builtin = sl_scan_applications_dir();
            NSSet *phs = sl_placeholder_bundle_ids(ws);
            if (builtin[bid] && ![phs containsObject:bid]) {
                res = @{@"ok": @NO, @"error": @"refusing to uninstall built-in system app"};
                return;
            }
            BOOL ok = sl_uninstall_bundle(ws, bid);
            res = @{@"ok": @(ok), @"bundle_id": bid};
        });
        sl_send_json_obj(fd, [res[@"ok"] boolValue] ? 200 : 400,
                         [res[@"ok"] boolValue] ? "OK" : "Bad Request", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/install") == 0) {
        char bidBuf[260] = "";
        NSString *bundleID = nil;
        if (sideload_extract_query_param(hdr.query, "bundle_id", bidBuf, sizeof(bidBuf)) && bidBuf[0] != '\0') {
            if (!sideload_valid_bundle_id(bidBuf)) {
                sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid bundle_id"});
                close(fd);
                return;
            }
            bundleID = @(bidBuf);
        }

        if (hdr.expect_continue) {
            const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
            (void)sl_write_all(fd, cont, strlen(cont));
        }

        [NSFileManager.defaultManager createDirectoryAtPath:kTempDir
                               withIntermediateDirectories:YES
                                                attributes:@{NSFilePosixPermissions: @0755}
                                                     error:nil];
        NSString *tmpPath = [kTempDir stringByAppendingPathComponent:
            [NSString stringWithFormat:@"%@.ipa", NSUUID.UUID.UUIDString]];
        const uint8_t *initial = (const uint8_t *)(hdrBuf + bodyOff);
        size_t initialLen = hdrLen - bodyOff;
        uint64_t written = 0;
        char errBuf[256] = "";
        int rc = sideload_stream_ipa_to_file(&hdr, initial, initialLen, sl_socket_read, &fd,
                                             tmpPath.fileSystemRepresentation, &written, errBuf, sizeof(errBuf));
        if (rc != 0) {
            [NSFileManager.defaultManager removeItemAtPath:tmpPath error:nil];
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"exit_code": @1, @"error": @(errBuf)});
            close(fd);
            return;
        }

        __block NSDictionary *instRes = nil;
        dispatch_sync(gOpQueue, ^{
            NSLog(@"[UniXNU Sideload] installing %@ (%llu bytes) bid=%@", tmpPath, (unsigned long long)written, bundleID ?: @"(auto)");
            instRes = sl_run_appinst_locked(tmpPath, bundleID);
            [NSFileManager.defaultManager removeItemAtPath:tmpPath error:nil];
        });
        sl_send_json_obj(fd, [instRes[@"ok"] boolValue] ? 200 : 500,
                         [instRes[@"ok"] boolValue] ? "OK" : "Internal Server Error", instRes);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/camera/discover") == 0) {
        static NSObject *guard;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ guard = [NSObject new]; });
        @synchronized (guard) {
            char *args[] = {"/usr/libexec/unixnu-camera", "--discover", NULL};
            pid_t pid;
            int rc = posix_spawn(&pid, args[0], NULL, NULL, args, environ);
            int status = 0;
            if (!rc) {
                pid_t result;
                do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
                rc = result < 0 ? errno : (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
            }
            sl_send_json_obj(fd, 200, "OK", @{@"ok": @(rc == 0), @"rc": @(rc),
                @"discovery": sl_cam_report(ASTON_DISCOVERY_STATUS)});
        }
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/camera/status") == 0) {
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            AstonCamStatus st = {0};
            int32_t rc = sl_cam_get_status_locked(&st);
            NSMutableDictionary *tables = [NSMutableDictionary dictionary];
            for (uint32_t i = 1; i < ASTON_CAM_MODE_COUNT; ++i)
                tables[sl_cam_name(i)] = @(sl_cam_load_table_locked(i) != nil);
            BOOL tbl = [tables[@"imx890"] boolValue];
            res = @{
                @"ok": @(rc == 0),
                @"rc": @(rc),
                @"service_open": @(gCamConn != 0),
                @"table_present": @(tbl),
                @"tables": tables,
                @"native_owner": @(gNativeOwner),
                @"native_front_lines": @(gFrontLines),
                @"native_focus_rc": @(gWideLens.error),
                @"native_focus_position": @(gWideLens.position),
                @"native_focus_moves": @(gWideLens.moves),
                @"native_focus_phase": @(gWideAF.phase),
                @"native_focus_scans": @(gWideAF.scans),
                @"native_focus_score": @(gWideAF.previous.score),
                @"native_focus_texture": @(gWideAF.previous.textured),
                @"native_focus_locked": @(gWideAF.haveLock && gWideAF.phase == AstonFocusIdle),
                @"native_exposure_rc": @(gFrontWriteError),
                @"native_digital_q10": @(gPreviewGains.digital),
                @"native_restarts": @(gNativeRestarts),
                @"native_last_grab_error": @(gNativeGrabError),
                @"provider": sl_cam_report(ASTON_PROVIDER_STATUS),
                @"discovery": sl_cam_report(ASTON_DISCOVERY_STATUS),
                @"sensor": sl_cam_name(st.stream_mode) ?: @"unknown",
                @"probe": sl_read_camera_probe(),
                @"status": sl_cam_status_dict(&st),
            };
        });
        sl_send_json_obj(fd, 200, "OK", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/camera/table") == 0) {
        NSData *body = sl_read_exact_body(fd, &hdr, hdrBuf + bodyOff, hdrLen - bodyOff, 8u * 1024u * 1024u);
        if (!body) {
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"missing or oversized body"});
            close(fd);
            return;
        }
        id obj = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
        NSDictionary *writes = [obj isKindOfClass:[NSDictionary class]] ? obj[@"writes"] : nil;
        uint32_t selected = writes ? sl_cam_mode(obj[@"sensor"]) : ASTON_CAM_MODE_COUNT;
        if (!sl_cam_matches(body, selected)) {
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Unrecognized PJE110 preview table"});
            close(fd);
            return;
        }
        __block BOOL saved = NO;
        dispatch_sync(gOpQueue, ^{
            [NSFileManager.defaultManager createDirectoryAtPath:kCamDir
                                   withIntermediateDirectories:YES
                                                    attributes:@{NSFilePosixPermissions: @0755}
                                                         error:nil];
            saved = [body writeToFile:sl_cam_path(selected) atomically:YES];
            if (saved) gCamTables[selected] = obj;
        });
        sl_send_json_obj(fd, saved ? 200 : 500, saved ? "OK" : "Internal Server Error", @{
            @"ok": @(saved),
            @"bytes": @(body.length),
            @"sensor": obj[@"sensor"] ?: @"",
            @"init_count": @([writes[@"initialize"] count]),
            @"mode_count": @([writes[@"preview_mode"] count]),
        });
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/camera/start") == 0) {
        char modeBuf[32] = "tpg";
        (void)sideload_extract_query_param(hdr.query, "mode", modeBuf, sizeof(modeBuf));
        NSString *modeStr = [NSString stringWithUTF8String:modeBuf];
        uint32_t camMode = sl_cam_mode(modeStr);
        if (camMode >= ASTON_CAM_MODE_COUNT) {
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"Unknown camera"});
            close(fd);
            return;
        }
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = sl_cam_start_locked(camMode, NO);
        });
        sl_send_json_obj(fd, [res[@"ok"] boolValue] ? 200 : 500,
                         [res[@"ok"] boolValue] ? "OK" : "Internal Server Error", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/camera/exposure") == 0) {
        char coarseBuf[32] = "", gainBuf[32] = "";
        (void)sideload_extract_query_param(hdr.query, "coarse", coarseBuf, sizeof(coarseBuf));
        (void)sideload_extract_query_param(hdr.query, "gain", gainBuf, sizeof(gainBuf));
        long coarse = coarseBuf[0] ? strtol(coarseBuf, NULL, 10) : -1;
        long gain = gainBuf[0] ? strtol(gainBuf, NULL, 10) : -1;
        __block int32_t rc = 0;
        dispatch_sync(gOpQueue, ^{
            if (gNativeOwner || gCamModeActive != ASTON_CAM_MODE_IMX890) { rc = -19; return; }
            NSMutableArray *list = [NSMutableArray array];
            if (coarse >= 4 && coarse <= 65535) {
                [list addObject:@{@"register": @(0x0202), @"value": @((coarse >> 8) & 0xff), @"value_bytes": @1, @"delay_us": @0}];
                [list addObject:@{@"register": @(0x0203), @"value": @(coarse & 0xff), @"value_bytes": @1, @"delay_us": @0}];
            }
            if (gain >= 0 && gain <= 1023) {
                [list addObject:@{@"register": @(0x0204), @"value": @((gain >> 8) & 0xff), @"value_bytes": @1, @"delay_us": @0}];
                [list addObject:@{@"register": @(0x0205), @"value": @(gain & 0xff), @"value_bytes": @1, @"delay_us": @0}];
            }
            if (list.count > 0) rc = sl_cam_send_writes_locked(list);
        });
        sl_send_json_obj(fd, rc == 0 ? 200 : 500, rc == 0 ? "OK" : "Internal Server Error", @{@"ok": @(rc == 0), @"rc": @(rc)});
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/camera/frame.jpg") == 0) {
        char bayerBuf[16] = "";
        (void)sideload_extract_query_param(hdr.query, "bayer", bayerBuf, sizeof(bayerBuf));
        uint32_t bayerOrder = bayerBuf[0] ? (uint32_t)strtoul(bayerBuf, NULL, 10) : UINT32_MAX;
        __block NSData *jpg = nil;
        __block int32_t errRc = -1;
        __block AstonCamFrameInfo fi = {0};
        dispatch_sync(gOpQueue, ^{
            if (gNativeOwner) { errRc = -16; return; }
            jpg = sl_cam_frame_locked(bayerOrder, nil, NO, &fi, &errRc);
        });
        if (!jpg) {
            sl_send_json_obj(fd, 503, "Service Unavailable", @{@"ok": @NO, @"rc": @(errRc), @"seq": @(fi.seq)});
        } else {
            sl_send_response(fd, 200, "OK", "image/jpeg", jpg.bytes, jpg.length);
        }
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/camera/stop") == 0) {
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = gNativeOwner ? @{@"ok": @NO, @"step": @"busy"} : sl_cam_stop_locked();
        });
        sl_send_json_obj(fd, 200, "OK", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "GET") == 0 && strcmp(hdr.path, "/api/system/reboot-bootloader") == 0) {
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = sl_reboot_reason_locked(ASTON_REBOOT_ACT_PROBE);
        });
        sl_send_json_obj(fd, [res[@"ok"] boolValue] ? 200 : 500,
                         [res[@"ok"] boolValue] ? "OK" : "Internal Server Error", res);
        close(fd);
        return;
    }

    if (strcmp(hdr.method, "POST") == 0 && strcmp(hdr.path, "/api/system/reboot-bootloader") == 0) {
        char actBuf[32] = "arm";
        char rebBuf[16] = "0";
        (void)sideload_extract_query_param(hdr.query, "action", actBuf, sizeof(actBuf));
        (void)sideload_extract_query_param(hdr.query, "reboot", rebBuf, sizeof(rebBuf));
        uint32_t action = ASTON_REBOOT_ACT_ARM_BOOTLOADER;
        if (strcmp(actBuf, "probe") == 0) {
            action = ASTON_REBOOT_ACT_PROBE;
        } else if (strcmp(actBuf, "arm") == 0) {
            action = ASTON_REBOOT_ACT_ARM_BOOTLOADER;
        } else if (strcmp(actBuf, "clear") == 0) {
            action = ASTON_REBOOT_ACT_CLEAR;
        } else {
            sl_send_json_obj(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"unknown action"});
            close(fd);
            return;
        }
        BOOL wantReboot = (strcmp(rebBuf, "1") == 0 || strcmp(rebBuf, "true") == 0);
        __block NSDictionary *res = nil;
        dispatch_sync(gOpQueue, ^{
            res = sl_reboot_reason_locked(action);
        });
        BOOL ok = [res[@"ok"] boolValue];
        BOOL rebootScheduled = NO;
        if (ok && wantReboot && action == ASTON_REBOOT_ACT_ARM_BOOTLOADER) {
            typedef int (*sl_reboot_fn)(int);
            sl_reboot_fn rebFn = (sl_reboot_fn)dlsym(RTLD_DEFAULT, "reboot");
            if (rebFn) {
                rebootScheduled = YES;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(300 * NSEC_PER_MSEC)),
                               dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    (void)rebFn(0);
                });
            }
        }
        NSMutableDictionary *mres = [res mutableCopy];
        mres[@"reboot_scheduled"] = @(rebootScheduled);
        sl_send_json_obj(fd, ok ? 200 : 500, ok ? "OK" : "Internal Server Error", mres);
        close(fd);
        return;
    }

    sl_send_json_obj(fd, 404, "Not Found", @{@"ok": @NO, @"error": @"endpoint not found"});
    close(fd);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        gJetsamRc = sl_raise_jetsam_limit(getpid(), 256);
        NSLog(@"[UniXNU Sideload] pid=%d jetsam_raise_rc=%d", (int)getpid(), gJetsamRc);
        BOOL bootRepair = YES;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
                long p = strtol(argv[++i], NULL, 10);
                if (p > 0 && p <= 65535) gListenPort = (uint16_t)p;
            } else if (strcmp(argv[i], "--no-boot-repair") == 0) {
                bootRepair = NO;
            }
        }

        gOpQueue = dispatch_queue_create("org.unixnu.sideloadd.ops", DISPATCH_QUEUE_SERIAL);
        gNetQueue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);

        [NSFileManager.defaultManager createDirectoryAtPath:kTempDir
                               withIntermediateDirectories:YES
                                                attributes:@{NSFilePosixPermissions: @0755}
                                                     error:nil];

        int sfd = socket(AF_INET, SOCK_STREAM, 0);
        if (sfd < 0) {
            NSLog(@"[UniXNU Sideload] socket() failed: %s", strerror(errno));
            return 1;
        }
        int one = 1;
        setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(gListenPort);
        if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            NSLog(@"[UniXNU Sideload] bind(%u) failed: %s", gListenPort, strerror(errno));
            close(sfd);
            return 1;
        }
        if (listen(sfd, 16) != 0) {
            NSLog(@"[UniXNU Sideload] listen() failed: %s", strerror(errno));
            close(sfd);
            return 1;
        }

        NSLog(@"[UniXNU Sideload] listening on 0.0.0.0:%u", gListenPort);

        sl_cam_listen();
        if (bootRepair) {
            for (int delaySec = 15; delaySec <= 45; delaySec += 30) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delaySec * NSEC_PER_SEC), gOpQueue, ^{
                    @autoreleasepool {
                        NSDictionary *rep = sl_repair_system_placeholders_locked();
                        NSDictionary *selfRes = sl_ensure_self_app_locked();
                        NSLog(@"[UniXNU Sideload] boot check (+%ds): placeholders found=%@ repaired=%@ reg=%@ self=%@",
                              delaySec, rep[@"found"], rep[@"repaired"], rep[@"registered"], selfRes[@"status"]);
                    }
                });
            }
        }

        for (;;) {
            int cfd = accept(sfd, NULL, NULL);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            dispatch_async(gNetQueue, ^{
                @autoreleasepool {
                    sl_handle_client(cfd);
                }
            });
        }
    }
    return 0;
}
