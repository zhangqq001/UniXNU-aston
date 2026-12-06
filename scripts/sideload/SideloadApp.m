// SPDX-License-Identifier: MIT
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>

static NSString *const kSideloadURL = @"http://127.0.0.1:8787/";

@interface UniXNUSideloadViewController : UIViewController <WKNavigationDelegate, WKUIDelegate>
@property (nonatomic, strong) WKWebView *webView;
@property (nonatomic, strong) UILabel *bannerLabel;
@property (nonatomic, assign) NSInteger retrySeq;
@end

@implementation UniXNUSideloadViewController

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithRed:0.059 green:0.078 blue:0.098 alpha:1.0];

    UIView *topBar = [[UIView alloc] init];
    topBar.translatesAutoresizingMaskIntoConstraints = NO;
    topBar.backgroundColor = [UIColor colorWithRed:0.098 green:0.129 blue:0.165 alpha:1.0];
    [self.view addSubview:topBar];

    UIView *divider = [[UIView alloc] init];
    divider.translatesAutoresizingMaskIntoConstraints = NO;
    divider.backgroundColor = [UIColor colorWithRed:0.157 green:0.204 blue:0.259 alpha:1.0];
    [topBar addSubview:divider];

    UILabel *titleLabel = [[UILabel alloc] init];
    titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
    titleLabel.text = @"UniXNU 侧载";
    titleLabel.textColor = [UIColor colorWithRed:0.933 green:0.953 blue:0.973 alpha:1.0];
    titleLabel.font = [UIFont systemFontOfSize:17.0 weight:UIFontWeightSemibold];
    [topBar addSubview:titleLabel];

    UIButton *refreshBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    refreshBtn.translatesAutoresizingMaskIntoConstraints = NO;
    [refreshBtn setTitle:@"刷新" forState:UIControlStateNormal];
    [refreshBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    refreshBtn.backgroundColor = [UIColor colorWithRed:0.161 green:0.212 blue:0.271 alpha:1.0];
    refreshBtn.titleLabel.font = [UIFont systemFontOfSize:14.0 weight:UIFontWeightMedium];
    refreshBtn.layer.cornerRadius = 8.0;
    [refreshBtn addTarget:self action:@selector(onRefreshTapped) forControlEvents:UIControlEventTouchUpInside];
    [topBar addSubview:refreshBtn];

    UIButton *safariBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    safariBtn.translatesAutoresizingMaskIntoConstraints = NO;
    [safariBtn setTitle:@"Safari打开" forState:UIControlStateNormal];
    [safariBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    safariBtn.backgroundColor = [UIColor colorWithRed:0.184 green:0.506 blue:0.969 alpha:1.0];
    safariBtn.titleLabel.font = [UIFont systemFontOfSize:14.0 weight:UIFontWeightMedium];
    safariBtn.layer.cornerRadius = 8.0;
    [safariBtn addTarget:self action:@selector(onSafariTapped) forControlEvents:UIControlEventTouchUpInside];
    [topBar addSubview:safariBtn];

    WKWebViewConfiguration *cfg = [[WKWebViewConfiguration alloc] init];
    self.webView = [[WKWebView alloc] initWithFrame:CGRectZero configuration:cfg];
    self.webView.translatesAutoresizingMaskIntoConstraints = NO;
    self.webView.navigationDelegate = self;
    self.webView.UIDelegate = self;
    self.webView.opaque = NO;
    self.webView.backgroundColor = self.view.backgroundColor;
    self.webView.scrollView.backgroundColor = self.view.backgroundColor;
    [self.view addSubview:self.webView];

    self.bannerLabel = [[UILabel alloc] init];
    self.bannerLabel.translatesAutoresizingMaskIntoConstraints = NO;
    self.bannerLabel.backgroundColor = [UIColor colorWithRed:0.12 green:0.16 blue:0.21 alpha:0.96];
    self.bannerLabel.textColor = [UIColor colorWithRed:0.95 green:0.80 blue:0.38 alpha:1.0];
    self.bannerLabel.font = [UIFont systemFontOfSize:14.0 weight:UIFontWeightMedium];
    self.bannerLabel.numberOfLines = 0;
    self.bannerLabel.textAlignment = NSTextAlignmentCenter;
    self.bannerLabel.layer.cornerRadius = 12.0;
    self.bannerLabel.layer.masksToBounds = YES;
    self.bannerLabel.hidden = YES;
    [self.view addSubview:self.bannerLabel];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [topBar.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [topBar.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [topBar.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [topBar.heightAnchor constraintEqualToConstant:48.0],

        [divider.leadingAnchor constraintEqualToAnchor:topBar.leadingAnchor],
        [divider.trailingAnchor constraintEqualToAnchor:topBar.trailingAnchor],
        [divider.bottomAnchor constraintEqualToAnchor:topBar.bottomAnchor],
        [divider.heightAnchor constraintEqualToConstant:1.0],

        [titleLabel.leadingAnchor constraintEqualToAnchor:topBar.leadingAnchor constant:16.0],
        [titleLabel.centerYAnchor constraintEqualToAnchor:topBar.centerYAnchor],

        [safariBtn.trailingAnchor constraintEqualToAnchor:topBar.trailingAnchor constant:-12.0],
        [safariBtn.centerYAnchor constraintEqualToAnchor:topBar.centerYAnchor],
        [safariBtn.heightAnchor constraintEqualToConstant:32.0],
        [safariBtn.widthAnchor constraintGreaterThanOrEqualToConstant:88.0],

        [refreshBtn.trailingAnchor constraintEqualToAnchor:safariBtn.leadingAnchor constant:-8.0],
        [refreshBtn.centerYAnchor constraintEqualToAnchor:topBar.centerYAnchor],
        [refreshBtn.heightAnchor constraintEqualToConstant:32.0],
        [refreshBtn.widthAnchor constraintGreaterThanOrEqualToConstant:58.0],

        [self.webView.topAnchor constraintEqualToAnchor:topBar.bottomAnchor],
        [self.webView.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [self.webView.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [self.webView.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],

        [self.bannerLabel.centerXAnchor constraintEqualToAnchor:self.webView.centerXAnchor],
        [self.bannerLabel.centerYAnchor constraintEqualToAnchor:self.webView.centerYAnchor],
        [self.bannerLabel.leadingAnchor constraintGreaterThanOrEqualToAnchor:self.view.leadingAnchor constant:24.0],
        [self.bannerLabel.trailingAnchor constraintLessThanOrEqualToAnchor:self.view.trailingAnchor constant:-24.0],
    ]];

    [self loadSideloadHome];
}

- (void)loadSideloadHome {
    NSURL *url = [NSURL URLWithString:kSideloadURL];
    NSURLRequest *req = [NSURLRequest requestWithURL:url
                                         cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                     timeoutInterval:10.0];
    [self.webView loadRequest:req];
}

- (void)onRefreshTapped {
    self.bannerLabel.hidden = YES;
    [self loadSideloadHome];
}

- (void)onSafariTapped {
    NSURL *url = [NSURL URLWithString:kSideloadURL];
    [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
}

- (void)scheduleRetryWithMessage:(NSString *)msg {
    self.bannerLabel.text = [NSString stringWithFormat:@"%@\n2 秒后自动重试连接 127.0.0.1:8787...", msg];
    self.bannerLabel.hidden = NO;
    NSInteger seq = ++self.retrySeq;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        __strong typeof(weakSelf) strongSelf = weakSelf;
        if (!strongSelf || strongSelf.retrySeq != seq) return;
        [strongSelf loadSideloadHome];
    });
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    (void)webView;
    (void)navigation;
    self.retrySeq++;
    self.bannerLabel.hidden = YES;
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)webView;
    (void)navigation;
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled) return;
    [self scheduleRetryWithMessage:[NSString stringWithFormat:@"本机侧载服务连接失败：%@", error.localizedDescription ?: @"服务启动中"]];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)webView;
    (void)navigation;
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled) return;
    [self scheduleRetryWithMessage:[NSString stringWithFormat:@"页面加载失败：%@", error.localizedDescription ?: @"未知错误"]];
}

- (void)webView:(WKWebView *)webView runJavaScriptAlertPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))completionHandler {
    (void)webView;
    (void)frame;
    if (self.presentedViewController) {
        completionHandler();
        return;
    }
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"UniXNU 侧载"
                                                                message:message
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addAction:[UIAlertAction actionWithTitle:@"确定" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        completionHandler();
    }]];
    [self presentViewController:ac animated:YES completion:nil];
}

- (void)webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))completionHandler {
    (void)webView;
    (void)frame;
    if (self.presentedViewController) {
        completionHandler(NO);
        return;
    }
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"确认操作"
                                                                message:message
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) {
        (void)a;
        completionHandler(NO);
    }]];
    [ac addAction:[UIAlertAction actionWithTitle:@"确定" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *a) {
        (void)a;
        completionHandler(YES);
    }]];
    [self presentViewController:ac animated:YES completion:nil];
}

- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration forNavigationAction:(WKNavigationAction *)navigationAction windowFeatures:(WKWindowFeatures *)windowFeatures {
    (void)configuration;
    (void)windowFeatures;
    if (!navigationAction.targetFrame.isMainFrame && navigationAction.request) {
        [webView loadRequest:navigationAction.request];
    }
    return nil;
}

@end

@interface UniXNUSideloadSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation UniXNUSideloadSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)connectionOptions {
    (void)session;
    (void)connectionOptions;
    if (![scene isKindOfClass:[UIWindowScene class]]) return;
    UIWindowScene *windowScene = (UIWindowScene *)scene;
    UIWindow *win = [[UIWindow alloc] initWithWindowScene:windowScene];
    win.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    win.rootViewController = [[UniXNUSideloadViewController alloc] init];
    self.window = win;
    [win makeKeyAndVisible];
}

@end

@interface UniXNUSideloadAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation UniXNUSideloadAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    (void)application;
    (void)launchOptions;
    return YES;
}

- (UISceneConfiguration *)application:(UIApplication *)application configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession options:(UISceneConnectionOptions *)options {
    (void)application;
    (void)options;
    UISceneConfiguration *cfg = [[UISceneConfiguration alloc] initWithName:@"Default Configuration"
                                                              sessionRole:connectingSceneSession.role];
    cfg.delegateClass = [UniXNUSideloadSceneDelegate class];
    return cfg;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([UniXNUSideloadAppDelegate class]));
    }
}
