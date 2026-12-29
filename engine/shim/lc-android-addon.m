// lc-android-addon.m — UIAddOn entry point for AndroidEngine.framework.
//
// The engine ships as a LiveContainer UIAddOn: the user imports the zip in
// LC, it lands in Documents/Tweaks/UIAddOns/AndroidEngine.framework, and
// LC's TweakLoader dlopen()s it into the LC host process at startup
// (LCBootstrap sets guestAppInfo LCTweakFolder=UIAddOns). The plugin then
// shows up in Settings → Add-ons with a toggle (disable = rename to
// .disabled, TweakLoader skips it next launch).
//
// This constructor only registers the add-on settings page (version /
// JIT-less toggle / engine log) with LCUITweakHelper, looked up at runtime
// so the framework never links the host. All Android app-list UI stays in
// the host overlay; the engine itself is started lazily by the host via
// dlopen+dlsym on the husk_* symbols, exactly as before.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdlib.h>

// Engine symbols from the translation layer (same binary).
extern int husk_unity_state(void);
extern char *husk_tl_attempt_log(void);
extern void husk_tl_free(void *);

// Host-side category (LCBootstrap.m); declared here, resolved at runtime.
@interface NSUserDefaults (LCAndroidAddOn)
+ (NSString *)lcAppUrlScheme;
@end

/// Host checks this via dlsym(RTLD_DEFAULT) to tell whether TweakLoader
/// already loaded the plugin in this process (vs. not installed/disabled).
__attribute__((visibility("default")))
int lc_android_engine_ready(void) { return 1; }

static NSString *LCAndroidFrameworkPath(void) {
    Dl_info info;
    if (!dladdr((const void *)lc_android_engine_ready, &info) || !info.dli_fname) return nil;
    // <...>/AndroidEngine.framework/AndroidEngine -> <...>/AndroidEngine.framework
    return [@(info.dli_fname) stringByDeletingLastPathComponent];
}

static NSString *LCAndroidVersionString(void) {
    NSString *plistPath = [LCAndroidFrameworkPath() stringByAppendingPathComponent:@"Info.plist"];
    NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    NSString *shortVersion = plist[@"CFBundleShortVersionString"];
    NSString *build = plist[@"CFBundleVersion"];
    if (shortVersion.length && build.length && ![shortVersion isEqualToString:build]) {
        return [NSString stringWithFormat:@"%@ (%@)", shortVersion, build];
    }
    return shortVersion.length ? shortVersion : (build.length ? build : @"未知版本");
}

// MARK: - Settings page (shown from Settings → Add-ons → AndroidEngine)

@interface LCAndroidAddOnSettingsViewController : UITableViewController
@end

@implementation LCAndroidAddOnSettingsViewController

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"安卓引擎";
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView { return 2; }

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return section == 0 ? 2 : 2;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    return section == 0 ? @"引擎" : @"启动";
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    return section == 0
        ? @"插件开关在「设置 → 插件管理」里；关闭后重启 LiveContainer 生效，App 页的安卓入口会提示未启用。"
        : @"免 JIT 需要先在 LiveContainer 设置里导入签名证书。";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"cell"];
    if (!cell) {
        cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1
                                      reuseIdentifier:@"cell"];
    }
    cell.accessoryView = nil;
    cell.accessoryType = UITableViewCellAccessoryNone;
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    if (indexPath.section == 0 && indexPath.row == 0) {
        cell.textLabel.text = @"版本";
        cell.detailTextLabel.text = LCAndroidVersionString();
    } else if (indexPath.section == 0 && indexPath.row == 1) {
        static NSString *const states[] = {@"空闲", @"启动中", @"运行中", @"失败", @"已结束"};
        int state = husk_unity_state();
        cell.textLabel.text = @"引擎状态";
        cell.detailTextLabel.text = (state >= 0 && state <= 4) ? states[state] : @"未知";
    } else if (indexPath.section == 1 && indexPath.row == 0) {
        cell.textLabel.text = @"免 JIT 启动";
        cell.detailTextLabel.text = nil;
        UISwitch *toggle = [UISwitch new];
        // Same defaults key the host overlay uses (LCAndroidEngine.jitlessEnabled).
        id stored = [NSUserDefaults.standardUserDefaults objectForKey:@"LCAndroidJITLess"];
        toggle.on = stored ? [stored boolValue] : YES;
        [toggle addTarget:self action:@selector(jitlessToggled:)
         forControlEvents:UIControlEventValueChanged];
        cell.accessoryView = toggle;
    } else {
        cell.textLabel.text = @"查看引擎日志";
        cell.detailTextLabel.text = nil;
        cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        cell.selectionStyle = UITableViewCellSelectionStyleDefault;
    }
    return cell;
}

- (void)jitlessToggled:(UISwitch *)sender {
    [NSUserDefaults.standardUserDefaults setBool:sender.on forKey:@"LCAndroidJITLess"];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    if (indexPath.section != 1 || indexPath.row != 1) return;
    char *raw = husk_tl_attempt_log();
    NSString *log = raw ? @(raw) : @"";
    if (raw) husk_tl_free(raw);
    if (!log.length) log = @"（暂无日志，先启动一个安卓应用）";

    UIViewController *viewer = [UIViewController new];
    viewer.title = @"引擎日志";
    viewer.view.backgroundColor = UIColor.systemBackgroundColor;
    UITextView *textView = [[UITextView alloc] initWithFrame:viewer.view.bounds];
    textView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    textView.editable = NO;
    textView.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
    textView.text = log;
    [viewer.view addSubview:textView];
    viewer.navigationItem.rightBarButtonItem =
        [[UIBarButtonItem alloc] initWithTitle:@"复制" style:UIBarButtonItemStylePlain
                                         target:self action:@selector(copyLog:)];
    objc_setAssociatedObject(viewer, @"logText", log, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [self.navigationController pushViewController:viewer animated:YES];
}

- (void)copyLog:(UIBarButtonItem *)sender {
    UIViewController *viewer = self.navigationController.topViewController;
    UIPasteboard.generalPasteboard.string =
        objc_getAssociatedObject(viewer, @"logText") ?: @"";
}

@end

// Global block (captures nothing): LCUITweakHelper derives the add-on
// identifier from dladdr of the block, which must land inside
// AndroidEngine.framework so it maps to "external.AndroidEngine.framework".
static UIViewController * (^const LCAndroidSettingsPageBuilder)(void) = ^UIViewController * {
    return [LCAndroidAddOnSettingsViewController new];
};

__attribute__((constructor))
static void LCAndroidAddOnConstructor(void) {
    static BOOL registered = NO;
    if (registered) return;
    // Only register inside the LC host itself — not when the framework is
    // injected into a guest app or a LiveProcess.
    if (![NSUserDefaults.lcAppUrlScheme isEqualToString:@"livecontainer"]) return;
    Class helper = objc_getClass("LCUITweakHelper");
    if (!helper) return;
    registered = YES;
    void (*registerPage)(Class, SEL, UIViewController * (^)(void)) =
        (void (*)(Class, SEL, UIViewController * (^)(void)))objc_msgSend;
    registerPage(helper, @selector(registerSettingsPage:), LCAndroidSettingsPageBuilder);
    NSLog(@"[AndroidEngine] UIAddOn registered (version %@)", LCAndroidVersionString());
}
