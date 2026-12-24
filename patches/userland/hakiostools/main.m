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

static NSString *hk_chg_state_name(int st) {
    switch (st) {
        case 0: return @"只读/待机";
        case 1: return @"SMB5 常规";
        case 2: return @"PD 协商中";
        case 3: return @"PPS 就绪";
        case 4: return @"PPS 升压";
        case 5: return @"直充中";
        case 6: return @"保护退出";
        default: return [NSString stringWithFormat:@"%d", st];
    }
}

static NSString *hk_apsd_name(int a) {
    if (a < 0) return @"--";
    if (a & (1 << 6)) return @"QC3.0";
    if (a & (1 << 5)) return @"QC2.0";
    if (a & (1 << 3)) return @"DCP";
    if (a & (1 << 2)) return @"CDP";
    if (a & (1 << 4)) return @"FLOAT";
    if (a & (1 << 0)) return @"SDP";
    return [NSString stringWithFormat:@"0x%x", a];
}

@interface HKToolsViewController : UITableViewController
@property (nonatomic, strong) UISwitch *hudSwitch;
@property (nonatomic, strong) UISwitch *rememberSwitch;
@property (nonatomic, strong) UISwitch *dataSwitch;
@property (nonatomic, strong) UISwitch *dbg1Switch;
@property (nonatomic, strong) UISwitch *dbg2Switch;
@property (nonatomic, strong) UISegmentedControl *chgModeSeg;
@property (nonatomic, strong) UISegmentedControl *chgCapSeg;
@property (nonatomic, strong) UISwitch *chgArmSwitch;
@property (nonatomic, strong) UISwitch *chg9vSwitch;
@property (nonatomic, copy) NSString *hudFooter;
@property (nonatomic, copy) NSString *dbgFooter;
@property (nonatomic, copy) NSString *chgFooter;
@property (nonatomic, strong) NSTimer *timer;
@end

@implementation HKToolsViewController

- (instancetype)init {
    self = [super initWithStyle:UITableViewStyleInsetGrouped];
    if (self) {
        self.title = @"工具箱";
        self.hudFooter = @"默认关闭，切换后下一帧立即生效。";
        self.dbgFooter = @"预留调试开关位置，状态会保存到 com.hakios.hud.plist。";
        self.chgFooter = @"默认 PD/PPS+启泵(2A 安全上限，4.40V/45°C/WDT5s 保护)；关启泵锁后可用 Fixed 9V。";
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

    self.chgModeSeg = [[UISegmentedControl alloc] initWithItems:@[@"只读", @"SMB5", @"PPS"]];
    self.chgModeSeg.frame = CGRectMake(0, 0, 168, 32);
    [self.chgModeSeg addTarget:self action:@selector(onChgModeChanged:) forControlEvents:UIControlEventValueChanged];

    self.chgCapSeg = [[UISegmentedControl alloc] initWithItems:@[@"1.5A", @"2A", @"2.5A", @"3A"]];
    self.chgCapSeg.frame = CGRectMake(0, 0, 184, 32);
    [self.chgCapSeg addTarget:self action:@selector(onChgCapChanged:) forControlEvents:UIControlEventValueChanged];

    self.chgArmSwitch = [self makeSwitchWithAction:@selector(onChgArmToggle:)];
    self.chg9vSwitch = [self makeSwitchWithAction:@selector(onChg9vToggle:)];
    [self loadControlStates];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self loadControlStates];
    [self updateTelemetryCells];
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
    /* Never reloadData / reloadSections in a timer: update labels in place so controls stay 100% responsive. */
    [self updateTelemetryCells];
}

- (void)loadControlStates {
    NSMutableDictionary *prefs = hk_load_prefs();
    int hudVal = 0;
    if (hk_sysctl_read_int("kern.hakios.hud_on", &hudVal) == 0) {
        self.hudSwitch.enabled = YES;
        self.hudSwitch.on = (hudVal != 0);
    } else {
        self.hudSwitch.enabled = NO;
    }
    self.rememberSwitch.on = [prefs[@"remember_hud"] boolValue];

    int dataVal = 0;
    if (hk_sysctl_read_int("kern.hakios.data_session", &dataVal) == 0) {
        self.dataSwitch.enabled = YES;
        self.dataSwitch.on = (dataVal != 0);
    } else {
        self.dataSwitch.enabled = NO;
    }
    self.dbg1Switch.on = [prefs[@"debug_flag_1"] boolValue];
    self.dbg2Switch.on = [prefs[@"debug_flag_2"] boolValue];

    int mode = 1, cap = 2000, arm = 0;
    if (hk_sysctl_read_int("kern.hakios.chg_mode", &mode) == 0) {
        self.chgModeSeg.selectedSegmentIndex = (mode >= 0 && mode <= 2) ? mode : 1;
        self.chgModeSeg.enabled = YES;
    } else {
        self.chgModeSeg.enabled = NO;
    }
    if (hk_sysctl_read_int("kern.hakios.chg_max_ma", &cap) == 0) {
        NSInteger idx = 1;
        if (cap <= 1600) idx = 0;
        else if (cap <= 2100) idx = 1;
        else if (cap <= 2600) idx = 2;
        else idx = 3;
        self.chgCapSeg.selectedSegmentIndex = idx;
        self.chgCapSeg.enabled = YES;
    } else {
        self.chgCapSeg.enabled = NO;
    }
    if (hk_sysctl_read_int("kern.hakios.chg_pps_arm", &arm) == 0) {
        self.chgArmSwitch.on = (arm != 0);
        self.chgArmSwitch.enabled = YES;
    } else {
        self.chgArmSwitch.enabled = NO;
    }
    int req9 = 0;
    if (hk_sysctl_read_int("kern.hakios.chg_pd_req_9v", &req9) == 0) {
        self.chg9vSwitch.on = (req9 != 0);
        self.chg9vSwitch.enabled = YES;
    } else {
        self.chg9vSwitch.enabled = NO;
    }
}

- (void)setFooterText:(NSString *)text forSection:(NSInteger)sec {
    if (sec == 0) self.hudFooter = text;
    else if (sec == 1) self.dbgFooter = text;
    else if (sec == 2) self.chgFooter = text;
    UITableViewHeaderFooterView *fv = [self.tableView footerViewForSection:sec];
    if (fv && fv.textLabel) {
        fv.textLabel.text = text;
        [fv setNeedsLayout];
    }
}

- (NSString *)detailTextForTelemetryPath:(NSIndexPath *)ip {
    if (ip.section == 3) {
        if (ip.row == 0) {
            int st = 0, err = 0;
            (void)hk_sysctl_read_int("kern.hakios.chg_state", &st);
            (void)hk_sysctl_read_int("kern.hakios.chg_last_err", &err);
            return err ? [NSString stringWithFormat:@"%@ (E%d)", hk_chg_state_name(st), err] : hk_chg_state_name(st);
        }
        if (ip.row == 1) {
            int vbus = -1, ibus = 0;
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_vbus_mv", &vbus);
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_ibus_ma", &ibus);
            if (vbus < 0) return @"--";
            double w = (double)vbus * (double)ibus / 1000000.0;
            return [NSString stringWithFormat:@"%.2fV / %dmA (%.1fW)", vbus / 1000.0, ibus, w];
        }
        if (ip.row == 2) {
            int vbat = -1, ibat = 0;
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_vbat_mv", &vbat);
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_ibat_ma", &ibat);
            return (vbat >= 0) ? [NSString stringWithFormat:@"%.3fV / %dmA", vbat / 1000.0, ibat] : @"--";
        }
        if (ip.row == 3) {
            int td = -1, tb = -1, flt = -1;
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_tdie_c10", &td);
            (void)hk_sysctl_read_int("kern.hakios.battery_temperature_c", &tb);
            (void)hk_sysctl_read_int("kern.hakios.chg_bq_flt_st", &flt);
            return [NSString stringWithFormat:@"%.1f°C / %d°C / 0x%x", td >= 0 ? td / 10.0 : 0.0, tb, flt >= 0 ? flt : 0];
        }
        if (ip.row == 4) {
            int fm = 0, fi = 0, pm = 0, pi = 0, rm = 0, ri = 0;
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_fixed_max_mv", &fm);
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_fixed_max_ma", &fi);
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_pps_max_mv", &pm);
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_pps_max_ma", &pi);
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_req_mv", &rm);
            (void)hk_sysctl_read_int("kern.hakios.chg_pd_req_ma", &ri);
            if (pm > 0) return [NSString stringWithFormat:@"PPS %.1fV/%dA → %.2fV/%dmA", pm / 1000.0, pi / 1000, rm / 1000.0, ri];
            if (fm > 0) return [NSString stringWithFormat:@"Fix %.1fV/%.2fA", fm / 1000.0, fi / 1000.0];
            return @"未收到 PDO";
        }
        int icl = -1, fcc = -1, apsd = -1, lines = 0;
        (void)hk_sysctl_read_int("kern.hakios.chg_smb_icl_ma", &icl);
        (void)hk_sysctl_read_int("kern.hakios.chg_smb_fcc_ma", &fcc);
        (void)hk_sysctl_read_int("kern.hakios.chg_smb_apsd", &apsd);
        (void)hk_sysctl_read_int("kern.hakios.chg_log_lines", &lines);
        return [NSString stringWithFormat:@"%@ %d/%dmA #%d", hk_apsd_name(apsd), icl, fcc, lines];
    }
    if (ip.section == 4) {
        if (ip.row == 0) {
            int v = 0;
            return (hk_sysctl_read_int("kern.hakios.hud_on", &v) == 0) ? (v ? @"开 (1)" : @"关 (0)") : @"--";
        }
        if (ip.row == 1) {
            struct hk_voice_vol_v1 vv = {0};
            size_t sz = sizeof(vv);
            return (sysctlbyname("kern.hakios.voice_vol_state", &vv, &sz, NULL, 0) == 0)
                ? [NSString stringWithFormat:@"%u / %u", vv.step, vv.max_step] : @"--";
        }
        if (ip.row == 2) {
            int mv = 0, ma = 0, chg = 0;
            if (hk_sysctl_read_int("kern.hakios.battery_voltage_mv", &mv) != 0 ||
                hk_sysctl_read_int("kern.hakios.battery_current_ma", &ma) != 0) return @"--";
            (void)hk_sysctl_read_int("kern.hakios.battery_charging", &chg);
            int am = ma < 0 ? -ma : ma;
            return [NSString stringWithFormat:@"%@ %.2fW (%dmA)", chg ? @"CHG" : @"PWR", (double)mv * (double)am / 1000000.0, ma];
        }
        int soc = 0, temp = 0;
        if (hk_sysctl_read_int("kern.hakios.battery_soc", &soc) != 0 ||
            hk_sysctl_read_int("kern.hakios.battery_temperature_c", &temp) != 0) return @"--";
        return [NSString stringWithFormat:@"%d%% / %d°C", soc, temp];
    }
    return @"";
}

- (void)updateTelemetryCells {
    for (NSIndexPath *ip in self.tableView.indexPathsForVisibleRows) {
        if (ip.section == 3 || ip.section == 4) {
            UITableViewCell *cell = [self.tableView cellForRowAtIndexPath:ip];
            if (cell && cell.detailTextLabel) {
                cell.detailTextLabel.text = [self detailTextForTelemetryPath:ip];
            }
        }
    }
}

- (void)onHudToggle:(UISwitch *)sw {
    int want = sw.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.hud_on", want);
    if (rc != 0) {
        sw.on = !sw.isOn;
        [self setFooterText:[NSString stringWithFormat:@"写入失败 (err=%d)", rc] forSection:0];
    } else {
        [self setFooterText:(want ? @"浮窗已开启（左上角 FPS / CPU / GPU / 功耗）。" : @"浮窗已关闭。") forSection:0];
        if (self.rememberSwitch.isOn) {
            NSMutableDictionary *prefs = hk_load_prefs();
            prefs[@"hud_on"] = @(want);
            hk_save_prefs(prefs);
        }
    }
    [self updateTelemetryCells];
}

- (void)onRememberToggle:(UISwitch *)sw {
    NSMutableDictionary *prefs = hk_load_prefs();
    prefs[@"remember_hud"] = @(sw.isOn);
    if (sw.isOn) {
        int hudVal = 0;
        if (hk_sysctl_read_int("kern.hakios.hud_on", &hudVal) == 0) prefs[@"hud_on"] = @(hudVal ? 1 : 0);
    }
    hk_save_prefs(prefs);
}

- (void)onDataToggle:(UISwitch *)sw {
    int want = sw.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.data_session", want);
    if (rc != 0) {
        sw.on = !sw.isOn;
        [self setFooterText:[NSString stringWithFormat:@"data_session 写入失败 (err=%d)", rc] forSection:1];
    } else {
        [self setFooterText:(want ? @"蜂窝数据会话已请求开启。" : @"蜂窝数据会话已关闭。") forSection:1];
    }
}

- (void)onDbgToggle:(UISwitch *)sw {
    NSMutableDictionary *prefs = hk_load_prefs();
    NSString *key = (sw.tag == 1) ? @"debug_flag_1" : @"debug_flag_2";
    prefs[key] = @(sw.isOn);
    hk_save_prefs(prefs);
    [self setFooterText:[NSString stringWithFormat:@"已保存 %@ = %d", key, sw.isOn ? 1 : 0] forSection:1];
}

- (void)onChgModeChanged:(UISegmentedControl *)seg {
    int m = (int)seg.selectedSegmentIndex;
    int rc = hk_sysctl_write_int("kern.hakios.chg_mode", m);
    NSString *msg = (rc == 0)
        ? [NSString stringWithFormat:@"已切到模式 %d（拔插回电脑后执行 usb> chglog 导日志）。", m]
        : [NSString stringWithFormat:@"chg_mode 写入失败 (err=%d)", rc];
    [self setFooterText:msg forSection:2];
    [self updateTelemetryCells];
}

- (void)onChgCapChanged:(UISegmentedControl *)seg {
    static const int caps[4] = { 1500, 2000, 2500, 3000 };
    int idx = (int)seg.selectedSegmentIndex;
    if (idx < 0 || idx > 3) return;
    int rc = hk_sysctl_write_int("kern.hakios.chg_max_ma", caps[idx]);
    NSString *msg = (rc == 0)
        ? [NSString stringWithFormat:@"已设置限流上限 %d mA。", caps[idx]]
        : [NSString stringWithFormat:@"chg_max_ma 写入失败 (err=%d)", rc];
    [self setFooterText:msg forSection:2];
    [self updateTelemetryCells];
}

- (void)onChgArmToggle:(UISwitch *)sw {
    int want = sw.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.chg_pps_arm", want);
    if (rc != 0) {
        sw.on = !sw.isOn;
        [self setFooterText:[NSString stringWithFormat:@"chg_pps_arm 写入失败 (err=%d)", rc] forSection:2];
    } else {
        [self setFooterText:(want ? @"已解锁启泵锁（仅在 PPS 就绪且温压正常时启泵）。" : @"启泵锁已关闭。") forSection:2];
    }
    [self updateTelemetryCells];
}

- (void)onChg9vToggle:(UISwitch *)sw {
    int want = sw.isOn ? 1 : 0;
    int rc = hk_sysctl_write_int("kern.hakios.chg_pd_req_9v", want);
    if (rc != 0) {
        sw.on = !sw.isOn;
        [self setFooterText:[NSString stringWithFormat:@"chg_pd_req_9v 写入失败 (err=%d)", rc] forSection:2];
    } else {
        [self setFooterText:(want ? @"已开启 Fixed 9V/2A（关闭启泵锁时生效，无泵）。" : @"Fixed 9V 已关闭。") forSection:2];
    }
    [self updateTelemetryCells];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView { return 5; }

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    if (section == 0) return 2;
    if (section == 1) return 3;
    if (section == 2) return 4;
    if (section == 3) return 6;
    return 4;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    if (section == 0) return @"性能浮窗 (HUD)";
    if (section == 1) return @"调试开关";
    if (section == 2) return @"快充控制 (lmi 33W)";
    if (section == 3) return @"快充实时遥测";
    return @"系统实时状态";
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == 0) return self.hudFooter;
    if (section == 1) return self.dbgFooter;
    if (section == 2) return self.chgFooter;
    if (section == 4) return @"每秒原地刷新；拔下充电头插回电脑后执行 usb> chglog 回读。";
    return nil;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)ip {
    if (ip.section <= 2) {
        UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        if (ip.section == 0) {
            if (ip.row == 0) { cell.textLabel.text = @"显示左上角 HUD"; cell.accessoryView = self.hudSwitch; }
            else { cell.textLabel.text = @"下次启动记住 HUD"; cell.accessoryView = self.rememberSwitch; }
        } else if (ip.section == 1) {
            if (ip.row == 0) { cell.textLabel.text = @"蜂窝数据开关"; cell.accessoryView = self.dataSwitch; }
            else if (ip.row == 1) { cell.textLabel.text = @"预留调试开关 1"; cell.accessoryView = self.dbg1Switch; }
            else { cell.textLabel.text = @"预留调试开关 2"; cell.accessoryView = self.dbg2Switch; }
        } else {
            if (ip.row == 0) { cell.textLabel.text = @"模式"; cell.accessoryView = self.chgModeSeg; }
            else if (ip.row == 1) { cell.textLabel.text = @"限流"; cell.accessoryView = self.chgCapSeg; }
            else if (ip.row == 2) { cell.textLabel.text = @"BQ25970 2:1 启泵"; cell.accessoryView = self.chgArmSwitch; }
            else { cell.textLabel.text = @"Fixed 9V (无泵)"; cell.accessoryView = self.chg9vSwitch; }
        }
        return cell;
    }

    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"val"];
    if (!cell) {
        cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"val"];
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
    }
    if (ip.section == 3) {
        static NSString *const titles[6] = {
            @"状态 / 错误码",
            @"输入 VBUS / IBUS",
            @"BQ VBAT / IBAT",
            @"TDIE / 电池温 / FLT",
            @"PD 挡位 / 请求",
            @"SMB5 / 类型 / 日志"
        };
        cell.textLabel.text = titles[ip.row];
    } else {
        static NSString *const titles[4] = {
            @"性能浮窗 (hud_on)",
            @"通话音量挡位",
            @"电池功率 (FG)",
            @"电量 / 温度"
        };
        cell.textLabel.text = titles[ip.row];
    }
    cell.detailTextLabel.text = [self detailTextForTelemetryPath:ip];
    return cell;
}

@end

@interface HKAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation HKAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    NSMutableDictionary *prefs = hk_load_prefs();
    if ([prefs[@"remember_hud"] boolValue] && prefs[@"hud_on"] != nil) {
        (void)hk_sysctl_write_int("kern.hakios.hud_on", [prefs[@"hud_on"] intValue] ? 1 : 0);
    }
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    HKToolsViewController *vc = [[HKToolsViewController alloc] init];
    self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:vc];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([HKAppDelegate class]));
    }
}
