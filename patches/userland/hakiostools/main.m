#import <UIKit/UIKit.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <string.h>

static NSString *const kHudPrefPath = @"/private/var/mobile/Library/Preferences/com.hakios.hud.plist";

struct hk_voice_vol_v1 {
    uint32_t version;
    uint32_t seq;
    uint32_t active;
    uint32_t step;
    uint32_t max_step;
};

static int hk_sysctl_read_int(const char *name, int *out) {
    int v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return errno ? errno : -1;
    if (out) *out = v;
    return 0;
}

static int hk_sysctl_write_int(const char *name, int v) {
    if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) != 0) return errno ? errno : -1;
    return 0;
}

static NSMutableDictionary *hk_load_prefs(void) {
    NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:kHudPrefPath];
    return d ? [d mutableCopy] : [NSMutableDictionary dictionary];
}

static void hk_save_prefs(NSDictionary *d) {
    NSString *dir = [kHudPrefPath stringByDeletingLastPathComponent];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    [d writeToFile:kHudPrefPath atomically:YES];
}

@interface HKToolsViewController : UITableViewController
@property (nonatomic, strong) UISwitch *hudSwitch;
@property (nonatomic, strong) UISwitch *rememberSwitch;
@property (nonatomic, strong) UISwitch *dataSwitch;
@property (nonatomic, strong) UISwitch *dbg1Switch;
@property (nonatomic, strong) UISwitch *dbg2Switch;
@property (nonatomic, copy) NSString *hudFooter;
@property (nonatomic, copy) NSString *dbgFooter;
@property (nonatomic, strong) NSTimer *timer;
@end

@implementation HKToolsViewController

- (instancetype)init {
    self = [super initWithStyle:UITableViewStyleInsetGrouped];
    if (self) {
        self.title = @"工具箱";
        self.hudFooter = @"默认关闭，切换后下一帧立即生效。";
        self.dbgFooter = @"预留调试开关位置，状态会保存到 com.hakios.hud.plist。";
    }
    return self;
}

- (UISwitch *)makeSwitchWithAction:(SEL)sel {
    UISwitch *sw = [[UISwitch alloc] init];
    [sw addTarget:self action:sel forControlEvents:UIControlEventValueChanged];
    return sw;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.navigationController.navigationBar.prefersLargeTitles = YES;
    self.hudSwitch = [self makeSwitchWithAction:@selector(onHudToggle:)];
    self.rememberSwitch = [self makeSwitchWithAction:@selector(onRememberToggle:)];
    self.dataSwitch = [self makeSwitchWithAction:@selector(onDataToggle:)];
    self.dbg1Switch = [self makeSwitchWithAction:@selector(onDbgToggle:)];
    self.dbg1Switch.tag = 1;
    self.dbg2Switch = [self makeSwitchWithAction:@selector(onDbgToggle:)];
    self.dbg2Switch.tag = 2;
    [self refreshAll];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self refreshAll];
    if (!self.timer) {
        self.timer = [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(onTimer) userInfo:nil repeats:YES];
    }
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [self.timer invalidate];
    self.timer = nil;
}

- (void)onTimer {
    [self refreshStatusSection];
}

- (void)refreshAll {
    NSDictionary *prefs = hk_load_prefs();
    int hudVal = 0;
    int hrc = hk_sysctl_read_int("kern.hakios.hud_on", &hudVal);
    if (hrc == 0) {
        [self.hudSwitch setOn:(hudVal != 0) animated:NO];
        self.hudFooter = hudVal ? @"当前内核状态：已开启（FPS / CPU / GPU）" : @"当前内核状态：已关闭";
    } else {
        self.hudSwitch.enabled = NO;
        self.hudFooter = [NSString stringWithFormat:@"无法读取 kern.hakios.hud_on (err=%d)", hrc];
    }
    id rem = prefs[@"RememberHud"];
    [self.rememberSwitch setOn:(rem ? [rem boolValue] : YES) animated:NO];

    int dataVal = 0;
    int drc = hk_sysctl_read_int("kern.hakios.data_session", &dataVal);
    if (drc == 0) {
        self.dataSwitch.enabled = YES;
        [self.dataSwitch setOn:(dataVal != 0) animated:NO];
    } else {
        self.dataSwitch.enabled = NO;
    }
    [self.dbg1Switch setOn:[prefs[@"DebugFlag1"] boolValue] animated:NO];
    [self.dbg2Switch setOn:[prefs[@"DebugFlag2"] boolValue] animated:NO];
    [self.tableView reloadData];
}

- (void)refreshStatusSection {
    int hudVal = 0;
    if (hk_sysctl_read_int("kern.hakios.hud_on", &hudVal) == 0 && self.hudSwitch.isOn != (hudVal != 0)) {
        [self.hudSwitch setOn:(hudVal != 0) animated:YES];
    }
    [self.tableView reloadSections:[NSIndexSet indexSetWithIndex:2] withRowAnimation:UITableViewRowAnimationNone];
}

- (void)onHudToggle:(UISwitch *)sender {
    int want = sender.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.hud_on", want);
    if (rc == 0) {
        NSMutableDictionary *prefs = hk_load_prefs();
        prefs[@"HudEnabled"] = @(want != 0);
        if (prefs[@"RememberHud"] == nil) prefs[@"RememberHud"] = @YES;
        hk_save_prefs(prefs);
        self.hudFooter = want ? @"当前内核状态：已开启（下一帧生效）" : @"当前内核状态：已关闭（下一帧生效）";
    } else {
        [sender setOn:!sender.isOn animated:YES];
        self.hudFooter = [NSString stringWithFormat:@"写入失败：errno=%d (%s)", rc, strerror(rc)];
    }
    [self.tableView reloadData];
}

- (void)onRememberToggle:(UISwitch *)sender {
    NSMutableDictionary *prefs = hk_load_prefs();
    prefs[@"RememberHud"] = @(sender.isOn);
    if (!sender.isOn) {
        prefs[@"HudEnabled"] = @NO;
    } else {
        int hudVal = 0;
        if (hk_sysctl_read_int("kern.hakios.hud_on", &hudVal) == 0) {
            prefs[@"HudEnabled"] = @(hudVal != 0);
        }
    }
    hk_save_prefs(prefs);
}

- (void)onDataToggle:(UISwitch *)sender {
    int want = sender.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.data_session", want);
    if (rc == 0) {
        self.dbgFooter = want ? @"蜂窝数据会话已请求开启。" : @"蜂窝数据会话已请求关闭。";
    } else {
        [sender setOn:!sender.isOn animated:YES];
        self.dbgFooter = [NSString stringWithFormat:@"切换蜂窝数据失败：errno=%d", rc];
    }
    [self.tableView reloadData];
}

- (void)onDbgToggle:(UISwitch *)sender {
    NSMutableDictionary *prefs = hk_load_prefs();
    NSString *key = sender.tag == 1 ? @"DebugFlag1" : @"DebugFlag2";
    prefs[key] = @(sender.isOn);
    hk_save_prefs(prefs);
    self.dbgFooter = [NSString stringWithFormat:@"%@ 已设为 %@", key, sender.isOn ? @"开" : @"关"];
    [self.tableView reloadData];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView { return 3; }

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    if (section == 0) return 2;
    if (section == 1) return 3;
    return 5;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    if (section == 0) return @"屏幕性能浮窗";
    if (section == 1) return @"调试开关";
    return @"实时状态";
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == 0) return self.hudFooter;
    if (section == 1) return self.dbgFooter;
    return @"每秒自动刷新";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)ip {
    if (ip.section < 2) {
        UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        if (ip.section == 0 && ip.row == 0) {
            cell.textLabel.text = @"性能浮窗 (FPS / CPU / GPU)";
            cell.detailTextLabel.text = @"左上角显示帧率、频率、占用率、温度与功耗";
            cell.accessoryView = self.hudSwitch;
        } else if (ip.section == 0 && ip.row == 1) {
            cell.textLabel.text = @"重启后记住浮窗状态";
            cell.detailTextLabel.text = @"关闭后每次开机均保持默认关闭";
            cell.accessoryView = self.rememberSwitch;
        } else if (ip.section == 1 && ip.row == 0) {
            cell.textLabel.text = @"蜂窝数据会话 (调试)";
            cell.detailTextLabel.text = @"直接读写 kern.hakios.data_session";
            cell.accessoryView = self.dataSwitch;
        } else if (ip.section == 1 && ip.row == 1) {
            cell.textLabel.text = @"调试开关 1 (预留)";
            cell.detailTextLabel.text = @"DebugFlag1";
            cell.accessoryView = self.dbg1Switch;
        } else {
            cell.textLabel.text = @"调试开关 2 (预留)";
            cell.detailTextLabel.text = @"DebugFlag2";
            cell.accessoryView = self.dbg2Switch;
        }
        cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
        return cell;
    }

    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    if (ip.row == 0) {
        int v = 0;
        int rc = hk_sysctl_read_int("kern.hakios.hud_on", &v);
        cell.textLabel.text = @"性能浮窗 (hud_on)";
        cell.detailTextLabel.text = rc == 0 ? (v ? @"开 (1)" : @"关 (0)") : @"不可用";
    } else if (ip.row == 1) {
        struct hk_voice_vol_v1 vv = {0};
        size_t sz = sizeof(vv);
        int rc = sysctlbyname("kern.hakios.voice_vol_state", &vv, &sz, NULL, 0);
        cell.textLabel.text = @"通话音量档位";
        cell.detailTextLabel.text = (rc == 0 && vv.version == 1)
            ? [NSString stringWithFormat:@"%u/%u (%@)", vv.step, vv.max_step, vv.active ? @"通话中" : @"空闲"]
            : @"不可用";
    } else if (ip.row == 2) {
        int mv = 0, ma = 0, chg = 0;
        int r1 = hk_sysctl_read_int("kern.hakios.battery_voltage_mv", &mv);
        int r2 = hk_sysctl_read_int("kern.hakios.battery_current_ma", &ma);
        (void)hk_sysctl_read_int("kern.hakios.battery_charging", &chg);
        cell.textLabel.text = @"功耗 (电压/电流)";
        if (r1 == 0 && r2 == 0 && mv > 0) {
            double w = ((double)mv * (double)ma) / 1000000.0;
            double aw = w < 0 ? -w : w;
            cell.detailTextLabel.text = [NSString stringWithFormat:@"%@ %.2f W (%dmV/%dmA)", chg ? @"充电" : @"放电", aw, mv, ma];
        } else {
            cell.detailTextLabel.text = @"不可用";
        }
    } else if (ip.row == 3) {
        int soc = 0, temp = 0;
        int r1 = hk_sysctl_read_int("kern.hakios.battery_soc", &soc);
        int r2 = hk_sysctl_read_int("kern.hakios.battery_temperature_c", &temp);
        cell.textLabel.text = @"电池 / 温度";
        cell.detailTextLabel.text = (r1 == 0)
            ? [NSString stringWithFormat:@"%d%% / %d°C", soc, r2 == 0 ? temp : 0]
            : @"不可用";
    } else {
        int reg = 0, dbm = 0;
        int r1 = hk_sysctl_read_int("kern.hakios.cellular_registered", &reg);
        int r2 = hk_sysctl_read_int("kern.hakios.cellular_dbm", &dbm);
        cell.textLabel.text = @"蜂窝注册 / 信号";
        cell.detailTextLabel.text = (r1 == 0)
            ? [NSString stringWithFormat:@"%@ / %d dBm", reg ? @"已注册" : @"未注册", r2 == 0 ? dbm : 0]
            : @"不可用";
    }
    return cell;
}

@end

@interface HKAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation HKAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:[[HKToolsViewController alloc] init]];
    self.window.rootViewController = nav;
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([HKAppDelegate class]));
    }
}
