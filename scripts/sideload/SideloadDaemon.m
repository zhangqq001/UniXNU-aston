// SPDX-License-Identifier: MIT
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <errno.h>
#import <ifaddrs.h>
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

static NSDictionary *sl_read_camera_probe(void) {
    static sl_io_matching_fn sNameMatching = NULL;
    static sl_io_get_matching_fn sGetMatching = NULL;
    static sl_io_create_props_fn sCreateProps = NULL;
    static sl_io_release_fn sRelease = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
        if (h) {
            sNameMatching = (sl_io_matching_fn)dlsym(h, "IOServiceNameMatching");
            sGetMatching = (sl_io_get_matching_fn)dlsym(h, "IOServiceGetMatchingService");
            sCreateProps = (sl_io_create_props_fn)dlsym(h, "IORegistryEntryCreateCFProperties");
            sRelease = (sl_io_release_fn)dlsym(h, "IOObjectRelease");
        }
    });
    if (!sNameMatching || !sGetMatching || !sCreateProps || !sRelease) {
        return @{@"present": @NO, @"error": @"iokit_unavailable"};
    }
    CFMutableDictionaryRef match = sNameMatching("AstonCameraProbe");
    if (!match) return @{@"present": @NO};
    uint32_t svc = sGetMatching(0u, match);
    if (!svc) return @{@"present": @NO};
    CFMutableDictionaryRef propsRef = NULL;
    int32_t kr = sCreateProps(svc, &propsRef, kCFAllocatorDefault, 0u);
    sRelease(svc);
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
    ];
    for (NSString *k in keys) {
        id v = rawProps[k];
        if ([v isKindOfClass:[NSNumber class]] || [v isKindOfClass:[NSString class]]) {
            out[k] = v;
        }
    }
    return out;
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
