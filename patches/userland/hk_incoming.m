#import <UIKit/UIKit.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

// The driver's single selected leg, version 1. No calls are initiated here.
struct hk_voice_v1 {
    uint32_t version, size, ready, imsa, ims, volte, cid, state, dir, type, cause, seq, len;
    char number[32];
    uint32_t reserved[4];
};
_Static_assert(sizeof(struct hk_voice_v1)==100,"voice ABI");
static BOOL sample(struct hk_voice_v1 *v) {
    size_t n = sizeof(*v);
    memset(v,0,n);
    return !sysctlbyname("kern.hakios.voice_state",v,&n,NULL,0) && n>=84 && v->version==1;
}
@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property(readonly) NSURL *bundleURL;
@end
@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)record;
@end
static void hk_check_incall(BOOL warm) {
    @try {
        NSString *bundle=@"com.apple.InCallService";
        NSString *path=@"/Applications/InCallService.app";
        NSFileManager *fm=NSFileManager.defaultManager;
        NSDictionary *info=[NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
        NSString *real=info[@"CFBundleIdentifier"];
        Class proxy=NSClassFromString(@"LSApplicationProxy");
        NSURL *url=[[proxy applicationProxyForIdentifier:bundle] bundleURL];
        NSURL *mobile=[[proxy applicationProxyForIdentifier:@"com.apple.mobilephone"] bundleURL];
        fprintf(stderr,"ring172 LS real=%s exe=%d proxy=%s phone=%d url=%d\n",real.UTF8String ?: "-",
            [fm fileExistsAtPath:[path stringByAppendingPathComponent:@"InCallService"]],url.path.UTF8String ?: "-",mobile!=nil,
            [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:@"system-call-controls:"]]);
        if (warm) {
            struct hk_voice_v1 v;
            if (!sample(&v) || v.state) return;
            NSString *exe=[path stringByAppendingPathComponent:@"InCallService"];
            if (!mobile || ![real isEqual:bundle] || ![info[@"CFBundleExecutable"] isEqual:@"InCallService"] ||
                ![fm isExecutableFileAtPath:exe] || ![exe.stringByResolvingSymlinksInPath isEqual:exe] ||
                (url && ![url.path isEqual:path])) {fprintf(stderr,"ring172 identity check stopped\n"); return;}
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0), ^{
                @try {
                    if (!url) {
                        LSApplicationWorkspace *ws=[NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
                        BOOL supported=[ws respondsToSelector:@selector(registerApplicationDictionary:)];
                        NSDictionary *record=@{@"ApplicationType":@"System", @"Path":path,
                            @"CFBundleIdentifier":real, @"CodeInfoIdentifier":real,
                            @"CompatibilityState":@0, @"IsDeletable":@NO, @"LSInstallType":@1};
                        BOOL ok=supported && [ws registerApplicationDictionary:record];
                        fprintf(stderr,"ring172 register supported=%d accepted=%d\n",supported,ok);
                    }
                } @catch (NSException *e) {fprintf(stderr,"ring172 register error=%s\n",e.name.UTF8String);return;}
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC),dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0), ^{
                struct hk_voice_v1 fresh;
                NSURL *registered=[[proxy applicationProxyForIdentifier:bundle] bundleURL];
                if (![registered.path isEqual:path] || !sample(&fresh) || fresh.state) {fprintf(stderr,"ring172 no verified idle launch\n");return;}
                void *sbs=dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",RTLD_LAZY);
                int (*launch)(CFStringRef,Boolean)=sbs ? dlsym(sbs,"SBSLaunchApplicationWithIdentifier") : NULL;
                int rc=launch ? launch(CFSTR("com.apple.InCallService"),true) : -1;
                fprintf(stderr,"ring172 suspended request result=%d\n",rc);
                });
            });
        }
    } @catch (NSException *e) {fprintf(stderr,"ring172 LS exception %s\n",e.name.UTF8String);}
}
@protocol HKNativeCenter <NSObject>
+ (id)sharedInstance;
- (id)incomingCall;
- (NSArray *)currentCalls;
@end
static id hk_get(id obj,NSString *key) {
    @try { return [obj respondsToSelector:NSSelectorFromString(key)] ? [obj valueForKey:key] : nil; }
    @catch (__unused NSException *e) { return nil; }
}
static void hk_read_native(void) {
    static uint32_t seq;
    static int reads;
    struct hk_voice_v1 v;
    if (!sample(&v) || v.dir!=2 || !(v.state==3 || v.state==6 || v.state==4)) return;
    if (seq!=v.seq) { seq=v.seq; reads=0; }
    if (reads>=4) return;
    ++reads;
    @try {
        Class cls=NSClassFromString(@"TUCallCenter");
        id<HKNativeCenter> cc=[cls respondsToSelector:@selector(sharedInstance)] ? [(Class<HKNativeCenter>)cls sharedInstance] : nil;
        id call=v.state==4 ? [cc currentCalls].firstObject : [cc incomingCall];
        id ctx=hk_get(call,@"displayContext"), handle=hk_get(call,@"handle");
        v.number[sizeof(v.number)-1]=0;
        NSString *number=[NSString stringWithUTF8String:v.number];
        fprintf(stderr,"ring172 received state=%u call=%d value=%d dest=%d network=%d ctx=%d\n",v.state,call!=nil,
            [number isEqual:hk_get(handle,@"value")],[number isEqual:hk_get(call,@"destinationID")],
            [number isEqual:hk_get(call,@"callerNameFromNetwork")],ctx!=nil);
        if (reads==2) {
            for (id obj in @[call ?: NSNull.null,ctx ?: NSNull.null]) {
                for (NSString *key in @[@"name",@"displayName",@"contactName",@"suggestedDisplayName",@"callerName",@"localizedCallerName",@"callDisplayName",@"formattedPhoneNumber",@"localizedLabel",@"remoteParticipantHandles"]) {
                    if (![obj respondsToSelector:NSSelectorFromString(key)]) continue;
                    id val=hk_get(obj,key);
                    fprintf(stderr,"ring172 %s.%s present=%d matches=%d\n",NSStringFromClass([obj class]).UTF8String,key.UTF8String,val!=nil,[number isEqual:val]);
                }
            }
        }
    } @catch (NSException *e) {fprintf(stderr,"ring172 read error=%s\n",e.name.UTF8String);}
}

// (k30 bili212-hud) Native-style vertical call volume HUD inside SpringBoard.
struct hk_voice_vol_v1 {
    uint32_t version;
    uint32_t seq;
    uint32_t active;
    uint32_t step;
    uint32_t max_step;
};
_Static_assert(sizeof(struct hk_voice_vol_v1) == 20, "voice vol HUD ABI");

static UIWindow *g_hk_vol_win;
static UIView *g_hk_vol_pill;
static UIView *g_hk_vol_fill;
static UIImageView *g_hk_vol_icon;
static UILabel *g_hk_vol_label;
static uint32_t g_hk_vol_hide_gen;

static UIWindowScene *hk_vol_find_scene(void) {
    UIApplication *app = [UIApplication sharedApplication];
    if (![app respondsToSelector:@selector(connectedScenes)]) return nil;
    UIWindowScene *fallback = nil;
    for (UIScene *sc in app.connectedScenes) {
        if (![sc isKindOfClass:[UIWindowScene class]]) continue;
        UIWindowScene *ws = (UIWindowScene *)sc;
        if (!fallback) fallback = ws;
        if (sc.activationState == UISceneActivationStateForegroundActive) return ws;
    }
    return fallback;
}

static void hk_vol_ensure_ui(void) {
    UIWindowScene *ws = hk_vol_find_scene();
    if (g_hk_vol_win) {
        if (ws && g_hk_vol_win.windowScene != ws) {
            g_hk_vol_win.windowScene = ws;
        }
        return;
    }
    CGRect bounds = ws ? ws.coordinateSpace.bounds : [UIScreen mainScreen].bounds;
    if (bounds.size.width < 10 || bounds.size.height < 10) {
        bounds = CGRectMake(0, 0, 393, 852);
    }
    UIWindow *w = ws ? [[UIWindow alloc] initWithWindowScene:ws] : [[UIWindow alloc] initWithFrame:bounds];
    w.frame = bounds;
    w.windowLevel = UIWindowLevelAlert + 500.0;
    w.backgroundColor = [UIColor clearColor];
    w.userInteractionEnabled = NO;
    w.hidden = YES;

    const CGFloat pillW = 50.0;
    const CGFloat pillH = 176.0;
    CGFloat pillY = bounds.size.height * 0.24;
    if (pillY < 100.0) pillY = 100.0;

    UIView *pill = [[UIView alloc] initWithFrame:CGRectMake(14.0, pillY, pillW, pillH)];
    pill.layer.cornerRadius = pillW * 0.5;
    pill.layer.masksToBounds = YES;
    pill.layer.borderWidth = 0.5;
    pill.layer.borderColor = [[UIColor colorWithWhite:1.0 alpha:0.22] CGColor];
    pill.backgroundColor = [UIColor colorWithWhite:0.12 alpha:0.78];
    pill.alpha = 0.0;

    if (NSClassFromString(@"UIVisualEffectView") && NSClassFromString(@"UIBlurEffect")) {
        UIBlurEffect *blur = [UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemChromeMaterialDark];
        UIVisualEffectView *vev = [[UIVisualEffectView alloc] initWithEffect:blur];
        vev.frame = pill.bounds;
        vev.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        [pill addSubview:vev];
    }

    UIView *fill = [[UIView alloc] initWithFrame:CGRectMake(0.0, pillH, pillW, 0.0)];
    fill.backgroundColor = [UIColor colorWithWhite:0.98 alpha:0.95];
    [pill addSubview:fill];

    UIImageView *icon = [[UIImageView alloc] initWithFrame:CGRectMake((pillW - 22.0) * 0.5, pillH - 34.0, 22.0, 22.0)];
    icon.contentMode = UIViewContentModeScaleAspectFit;
    icon.tintColor = [UIColor colorWithWhite:1.0 alpha:0.95];
    [pill addSubview:icon];

    UILabel *lbl = [[UILabel alloc] initWithFrame:CGRectMake(0.0, 12.0, pillW, 18.0)];
    lbl.textAlignment = NSTextAlignmentCenter;
    lbl.font = [UIFont systemFontOfSize:11.0 weight:UIFontWeightSemibold];
    lbl.textColor = [UIColor colorWithWhite:1.0 alpha:0.75];
    lbl.hidden = YES;
    [pill addSubview:lbl];

    [w addSubview:pill];
    g_hk_vol_win = w;
    g_hk_vol_pill = pill;
    g_hk_vol_fill = fill;
    g_hk_vol_icon = icon;
    g_hk_vol_label = lbl;
    fprintf(stderr, "hk_hud: call volume HUD window created (%gx%g)\n",
        (double)bounds.size.width, (double)bounds.size.height);
}

static void hk_vol_hide(BOOL immediate) {
    if (!g_hk_vol_win || g_hk_vol_win.hidden) return;
    if (immediate) {
        g_hk_vol_pill.alpha = 0.0;
        g_hk_vol_win.hidden = YES;
        return;
    }
    uint32_t gen = g_hk_vol_hide_gen;
    [UIView animateWithDuration:0.25 animations:^{
        if (g_hk_vol_hide_gen == gen) g_hk_vol_pill.alpha = 0.0;
    } completion:^(__unused BOOL finished) {
        if (g_hk_vol_hide_gen == gen && g_hk_vol_pill.alpha <= 0.01) {
            g_hk_vol_win.hidden = YES;
        }
    }];
}

static void hk_vol_show(uint32_t step, uint32_t max_step) {
    if (max_step == 0) max_step = 5;
    if (step > max_step) step = max_step;
    hk_vol_ensure_ui();
    if (!g_hk_vol_win) return;

    const CGFloat pillW = g_hk_vol_pill.bounds.size.width;
    const CGFloat pillH = g_hk_vol_pill.bounds.size.height;
    CGFloat frac = (CGFloat)step / (CGFloat)max_step;
    CGFloat fillH = pillH * frac;

    NSString *sym = (step == 0) ? @"speaker.slash.fill" :
                    (step <= 2) ? @"speaker.wave.1.fill" :
                    (step <= 4) ? @"speaker.wave.2.fill" : @"speaker.wave.3.fill";
    UIImage *img = [UIImage respondsToSelector:@selector(systemImageNamed:)] ? [UIImage systemImageNamed:sym] : nil;
    if (img) {
        g_hk_vol_icon.image = [img imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
        g_hk_vol_icon.hidden = NO;
        g_hk_vol_icon.tintColor = (fillH >= 28.0) ? [UIColor colorWithWhite:0.15 alpha:0.9]
                                                  : [UIColor colorWithWhite:1.0 alpha:0.95];
        g_hk_vol_label.hidden = YES;
    } else {
        g_hk_vol_icon.hidden = YES;
        g_hk_vol_label.hidden = NO;
        g_hk_vol_label.text = (step == 0) ? @"OFF" : [NSString stringWithFormat:@"%u", step];
        g_hk_vol_label.textColor = (fillH >= pillH - 22.0) ? [UIColor colorWithWhite:0.15 alpha:0.9]
                                                           : [UIColor colorWithWhite:1.0 alpha:0.9];
    }

    g_hk_vol_win.hidden = NO;
    uint32_t my_gen = ++g_hk_vol_hide_gen;
    [UIView animateWithDuration:0.14 delay:0.0 options:UIViewAnimationOptionCurveEaseOut | UIViewAnimationOptionBeginFromCurrentState animations:^{
        g_hk_vol_pill.alpha = 1.0;
        g_hk_vol_fill.frame = CGRectMake(0.0, pillH - fillH, pillW, fillH);
    } completion:nil];

    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1700 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        if (g_hk_vol_hide_gen == my_gen) {
            hk_vol_hide(NO);
        }
    });
}

static void hk_vol_poll(void) {
    static BOOL inited = NO;
    static uint32_t last_seq = 0;
    static uint32_t last_active = 0;
    struct hk_voice_vol_v1 v;
    size_t n = sizeof(v);
    if (sysctlbyname("kern.hakios.voice_vol_state", &v, &n, NULL, 0) != 0 ||
        n < sizeof(v) || v.version != 1) {
        return;
    }
    if (!inited) {
        inited = YES;
        last_seq = v.seq;
        last_active = v.active;
        return;
    }
    if (v.active == 0 && last_active != 0) {
        last_active = 0;
        last_seq = v.seq;
        hk_vol_hide(NO);
        return;
    }
    last_active = v.active;
    if (v.seq != last_seq) {
        last_seq = v.seq;
        if (v.active != 0) {
            @try {
                hk_vol_show(v.step, v.max_step);
                fprintf(stderr, "hk_hud: call vol %u/%u (seq=%u)\n", v.step, v.max_step, v.seq);
            } @catch (NSException *e) {
                fprintf(stderr, "hk_hud: exception %s\n", e.name.UTF8String);
            }
        }
    }
}


static void hk_hud_sync_boot_pref(void) {
    @try {
        int val = 0; // default OFF
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/private/var/mobile/Library/Preferences/com.hakios.hud.plist"];
        if (d) {
            id rem = d[@"RememberHud"];
            BOOL remember = rem ? [rem boolValue] : YES;
            if (remember && [d[@"HudEnabled"] boolValue]) {
                val = 1;
            }
        }
        int rc = sysctlbyname("kern.hakios.hud_on", NULL, NULL, &val, sizeof(val));
        fprintf(stderr, "hk_hud: boot pref hud_on=%d rc=%d\n", val, rc);
    } @catch (NSException *e) {
        fprintf(stderr, "hk_hud: boot pref ex=%s\n", e.name.UTF8String);
    }
}

void hk_incoming_start(void) {
    static dispatch_source_t monitor;
    monitor=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
    dispatch_source_set_timer(monitor,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),500*NSEC_PER_MSEC,50*NSEC_PER_MSEC);
    dispatch_source_set_event_handler(monitor, ^{ @autoreleasepool { hk_read_native(); } });
    dispatch_resume(monitor);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,35*NSEC_PER_SEC),dispatch_get_main_queue(), ^{hk_check_incall(YES);});
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,55*NSEC_PER_SEC),dispatch_get_main_queue(), ^{hk_check_incall(NO);});
    static dispatch_source_t vol_timer;
    vol_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(vol_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 80 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(vol_timer, ^{ @autoreleasepool { hk_vol_poll(); } });
    dispatch_resume(vol_timer);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hk_hud_sync_boot_pref(); });
    fprintf(stderr,"ring172 ready native only + call vol HUD + hudctl\n");
}
