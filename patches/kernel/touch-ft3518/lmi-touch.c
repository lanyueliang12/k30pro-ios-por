/*
 * The lmi FT3518 touch driver, from Fsasdddd/lmi-uefi-touch-gpu (tools/lmi-touch.c).
 *
 * That build compiles it freestanding, with
 *
 *   --target=aarch64-none-elf -ffreestanding -fno-builtin
 *   -fno-stack-protector -mno-outline-atomics -mgeneral-regs-only
 *
 * because a bare kernel has no stack-protector handler and no UBSan runtime.
 * Built with XNU's own flags it instead references
 *
 *   ___stack_chk_fail / ___stack_chk_guard
 *   ___ubsan_handle_add_overflow_minimal / ___ubsan_handle_sub_overflow_minimal
 *
 * none of which exist in this kernel, so every call into the driver went through
 * a canary check to an address that was never filled in -- one more way to hang
 * before the first log line.
 *
 * The kernel build now passes the same guards for this one file; nothing else in
 * the kernel changes. The shims it needs live in lmi-touch-shims.c, and its
 * results go into lmi-touch-record.c as well as the loader's log.
 */
#define LMI_TOUCH_COMPACT_LOG 1
/* lmi FT3518 bring-up. No firmware or storage writes.
 * GPIO offsets: Xiaomi lmi-q-oss pinctrl-kona.c SOUTH bank and live DT.
 * mode1 inherited-state probe; mode2 inherited-state samples.
 * mode3 board GPIO power/reset probe; mode4 board GPIO power/reset samples.
 * mode5 additionally votes liveDT ldoc1=1.8V, probe only; mode6 posts samples.
 * Changed pins return to their original state. Exact chip ID gates samples.
 */
typedef unsigned int u32;
typedef unsigned long long u64;
typedef unsigned char u8;
#include "lmi-touch-timing.h"
/* the kernel-side names live in lmi-touch-shims.c (see the note there) */
extern u64 lmi_shim_io_map(u64, u64);
extern u64 lmi_shim_io_map_memory(u64, u64);
extern void lmi_shim_delay(u32, u32);
extern void lmi_shim_log_line(const char *);
extern void lmi_shim_log_hex(u64);
extern int lmi_shim_boot_arg(const char *, void *, int);
extern void *lmi_shim_current_thread(void);
extern int lmi_shim_terminate(void *);
extern void lmi_shim_touch_post(u32, u32, u32, u32);
extern int lmi_shim_screen_off(void);
extern int lmi_shim_irq_init(volatile u32 *gpio39_pin);
extern int lmi_shim_irq_wait(u32 timeout_us);
extern int lmi_shim_i2c_init(volatile u32 *sda_pin, volatile u32 *scl_pin);
extern int lmi_shim_i2c_read_reg(u8 reg, u8 *data, int count);
extern int lmi_shim_i2c_write_reg(u8 reg, const u8 *data, int count);
extern void *lmi_shim_user_regs(void *);
extern int lmi_shim_thread_info(void *,int,int *,u32 *);
/* a page that survives the run, for the numbers a photo cannot show */
extern void lmi_touch_note(const char *, unsigned long long);
/* draw one line on purpose, while the console is otherwise off */
extern void hakios_console_force_line(const char *);
/* a solid bar on the panel: one store into the scanout buffer, no text path */
extern void hakios_band(u32 stage);
/* a number as that many blocks: for values too small to read as a colour */
extern void hakios_blocks(u32 count, u32 row);
/* what the injected library reported through a write to the device */
extern volatile u32 hakios_inject_progress;
/* counts kept by the device driver, redrawn here so they survive a repaint */
extern volatile u32 hakios_touch_opens;
extern volatile u32 hakios_touch_reads;
#define io_map            lmi_shim_io_map
#define io_map_memory     lmi_shim_io_map_memory
#define delay             lmi_shim_delay
#define log_line          lmi_shim_log_line
#define log_hex           lmi_shim_log_hex
#define boot_arg          lmi_shim_boot_arg
#define current_thread    lmi_shim_current_thread
#define terminate         lmi_shim_terminate
#define touch_post        lmi_shim_touch_post
#define user_regs         lmi_shim_user_regs
#define thread_info       lmi_shim_thread_info
#ifdef LMI_TOUCH_SMP
extern void smp_touch_poll(const u8 *,u32);
#endif
struct bus { volatile u32 *pin[5]; u32 cfg[5], io[5]; };
static void pause_us(u32 n) { delay(n, 1000); }
/*
 * loader_return_after, checked from the touch loop.
 *
 * The kernel's own timer for this (loader_return_timer_init) uses thread_call,
 * which on this port never fired: the driver's polling kept the machine busy and
 * the run went on with no way to fetch its log. This is the same budget, read
 * from a place that is guaranteed to run -- and it no longer depends on the
 * command line: the loader this device boots from writes its own fixed line and
 * never passes loader_return_after on, so the read came back empty on every run
 * and deadline stayed 0. LMI_TOUCH_LOG_SECS is the default for a log run: long
 * enough for launchd and the window server to speak, short enough not to wait.
 * A loader that does pass the argument still wins.
 */
#define LMI_TOUCH_LOG_SECS 40

extern void loader_return(void);
extern void loader_return_now(void);
extern void clock_interval_to_deadline(u32 interval, u32 scale_factor, u64 *result);

static int
lmi_touch_budget_expired(void)
{
	static u64 deadline;
	static int armed;

	if (!armed) {
		u32 seconds = 0;

		armed = 1;
		if (!boot_arg("loader_return_after", &seconds, 4) || seconds == 0) {
			/*
			 * No budget: the touch thread does not end the run. The exit is
			 * armed by loader_return_timer_init instead, a thread_call -- which
			 * this port does run, hv_wdt_pet's heartbeat is one. The default
			 * tried here ended the run on the first poll instead: the desktop
			 * and the touch panel were never brought up at all.
			 */
			deadline = 0;
		} else {
			clock_interval_to_deadline(seconds, 1000000000u, &deadline);
		}
	}
	if (deadline == 0) {
		return 0;
	}
	{
		u64 now;

		clock_interval_to_deadline(0, 1000000000u, &now);
		if (now >= deadline) {
			deadline = 0;
			return 1;
		}
	}
	return 0;
}



#ifdef LMI_TOUCH_COMPACT_LOG
/* Runtime GPU builds retain all touch operations and guards; omit only the
 * old per-register diagnostic labels to stay inside the audited RX region. */
#define field(label,value) ((void)(value))
#else
static void field(const char *s, u64 n) { log_line(s); log_hex(n); }
#endif
/* Called only by the two bounded ustacks snapshots, on the selected process.
 * Saved user state is diagnostic, not a live CPU sample. No user dereferences.
 */
void *lmi_ustacks_regs(void *thread) {
    u64 *s=user_regs(thread);
    if(s && *(u32 *)s==21) {
        int info[10];u32 count=10;
        field("LMI_USTATE_THREAD\n",(u64)thread);
        if(thread_info(thread,3,info,&count)==0 && count==10) {
            field("LMI_USTATE_RUN_STATE\n",info[6]);
            field("LMI_USTATE_USER_US\n",(u64)(u32)info[0]*1000000+(u32)info[1]);
            field("LMI_USTATE_SYSTEM_US\n",(u64)(u32)info[2]*1000000+(u32)info[3]);
        }
        field("LMI_USTATE_PC\n",s[0x108/8]);
        field("LMI_USTATE_FAR\n",s[0x118/8]);
        field("LMI_USTATE_ESR\n",*(u32 *)((u8 *)s+0x120));
        field("LMI_USTATE_X8\n",s[(8+8*8)/8]);
        field("LMI_USTATE_X19\n",s[(8+19*8)/8]);
        field("LMI_USTATE_X20\n",s[(8+20*8)/8]);
    }
    return s;
}
static void fence(void) { __asm__ volatile("dsb sy" ::: "memory"); }
/* GPIO36 = SE13 IO0/SDA, GPIO37 = SE13 IO1/SCL.
 * Drive only low; release high by clearing OE, retaining pull/drive fields.
 */
static u32 k30_line_cfg_hi[2], k30_line_cfg_lo[2];
static int k30_line_ready[2];
static void line(struct bus *b, int i, int high) {
    if (__builtin_expect(i < 2 && k30_line_ready[i], 1)) {
        b->pin[i][0] = high ? k30_line_cfg_hi[i] : k30_line_cfg_lo[i];
    } else {
        u32 cfg = (b->cfg[i] & ~((15u << 2) | (1u << 9) | 3u)) | 3u;
        b->pin[i][1] = b->io[i] & ~2u;
        if (i < 2) {
            k30_line_cfg_hi[i] = cfg;
            k30_line_cfg_lo[i] = cfg | (1u << 9);
            k30_line_ready[i] = 1;
        }
        b->pin[i][0] = cfg | (high ? 0 : 1u << 9);
    }
    fence(); lmi_touch_edge_delay();
}
static int level(struct bus *b, int i) { return b->pin[i][1] & 1; }
static int clock_high(struct bus *b) {
    line(b, 1, 1);
    for (int n=0;n<100;n++) { if(level(b,1)) return 1; lmi_touch_edge_delay(); }
    return 0;
}
static void stop(struct bus *b) {
    line(b,1,0); line(b,0,0); clock_high(b); line(b,0,1);
}
static int start(struct bus *b) {
    line(b,0,1);
    if(!clock_high(b) || !level(b,0)) return 0;
    line(b,0,0); line(b,1,0); return 1;
}
static int send(struct bus *b,u8 v) {
    for(int n=7;n>=0;n--) {
        line(b,0,(v>>n)&1); if(!clock_high(b))return 0; line(b,1,0);
    }
    line(b,0,1); if(!clock_high(b))return 0;
    int ack=!level(b,0); line(b,1,0); return ack;
}
static int receive(struct bus *b,u8 *out,int last) {
    u8 v=0; line(b,0,1);
    for(int n=0;n<8;n++) {
        if(!clock_high(b))return 0;
        v=(v<<1)|level(b,0); line(b,1,0);
    }
    line(b,0,last); if(!clock_high(b))return 0;
    line(b,1,0); line(b,0,1); *out=v; return 1;
}
static int read_reg(struct bus *b,u8 reg,u8 *data,int count) {
    int hr=lmi_shim_i2c_read_reg(reg,data,count);
    if(hr>=0) return hr;
    int ok=start(b) && send(b,0x70) && send(b,reg) && start(b) && send(b,0x71);
    for(int i=0;ok && i<count;i++)ok=receive(b,&data[i],i==count-1);
    stop(b); return ok;
}
/*
 * The driver as published only ever reads. The chip is not on the radio until it
 * is told to be: FT3518 leaves reset in a standby state, its whole report area
 * reads ff, and the interrupt line stays idle -- which is exactly what the
 * counters show (15 blocks lit on the header, none on the IRQ). Writing the
 * device mode register is what starts the scan engine.
 *
 * A write is: start, address+w, register, data..., stop. The panel acknowledges
 * each byte the same way a read does.
 */
static int write_reg(struct bus *b,u8 reg,const u8 *data,int count) {
    int hr=lmi_shim_i2c_write_reg(reg,data,count);
    if(hr>=0) return hr;
    int ok=start(b) && send(b,0x70) && send(b,reg);
    for(int i=0;ok && i<count;i++)ok=send(b,data[i]);
    stop(b); return ok;
}

/*
 * Bring the panel out of standby and into reporting mode, and say whether it
 * took it.
 *
 * The sequence is the one Xiaomi's own fts_ts driver uses when it resumes:
 * GESTURE/DEVICE_MODE first to normal operation, then a read-back of the same
 * register to confirm the write landed. A chip that answers 0x5452 but refuses
 * this write would still be silent afterwards, and the read-back is how that is
 * told apart from a panel that is now reporting.
 */
static int touch_start_scanning(struct bus *b) {
    u8 mode[3] = { 0x00, 0x00, 0x00 };      /* FA? no: DEVICE_MODE, normal  */
    u8 back[3] = { 0, 0, 0 };
    int wrote, readback;

    /* 0x00 = DEVICE_MODE. 0x00 = normal working (no gesture, no sleep). */
    wrote = write_reg(b, 0x00, mode, 1);

    /* The same register read back: a value that is not ff says the write stuck. */
    readback = read_reg(b, 0x00, back, 1);

    /* 0x8C = TOUCH_POWER_MODE: 0x01 = the scan engine on. */
    {
        u8 on[1] = { 0x01 };
        wrote = write_reg(b, 0x8C, on, 1) && wrote;
    }

    return wrote && readback && back[0] != 0xFF;
}
static u32 scale(u32 n,u32 max) { return (n>max?max:n)*65535u/max; }
static void output(struct bus *b,int i,int high) {
    /* Only board-DT reset38 / enable72. Keep inherited pull/drive settings. */
    b->pin[i][1]=high?2u:0u;
    b->pin[i][0]=(b->cfg[i]&~(15u<<2))|(1u<<9);
    fence();
}
/* Live DT: cmd-db80860000/20000, apps RSC DRV2=18220000, TCS offsetd00.
 * Request only DT resource ldoc1 at its declared1800mV. Active TCS group
 * starts at0 in the liveDT (type2,count2), matching vendor rpmh-rsc.c.
 */
static int supply(void) {
    u8 *db=(u8 *)io_map_memory(0x80860000,0x20000);
    if(!db)return 0;
    field("LMI_TOUCH_CMD_DB_MAGIC\n",*(u32 *)(db+4));
    if(*(u32 *)(db+4)!=0x0c0330db)return 0;
    u32 addr=0;
    for(int s=0;s<8;s++) {
        unsigned short *v=(unsigned short *)(db+8+s*16);
        u32 off=144u+v[1],count=v[3];
        if(!v[0] || count>512 || off>0x20000 || count*24u>0x20000-off)continue;
        for(u32 j=0;j<count;j++) {
            u8 *p=db+off+24*j;
            if(p[0]=='l'&&p[1]=='d'&&p[2]=='o'&&p[3]=='c'&&p[4]=='1'&&p[5]==0&&p[6]==0&&p[7]==0)
                addr=*(u32 *)(p+16);
        }
    }
    field("LMI_TOUCH_LDOC1_ADDRESS\n",addr);
    if(!addr || ((addr>>16)&15)!=4)return 0;
    volatile u32 *r=(volatile u32 *)io_map(0x18220000,0x10000);
    if(!r)return 0;
    volatile u32 *t=r+0xd00/4;
    field("LMI_TOUCH_TCS_STATUS\n",t[0x18/4]);
    field("LMI_TOUCH_TCS_CONTROL\n",t[0x14/4]);
    field("LMI_TOUCH_TCS_COMMAND_ENABLE\n",t[0x1c/4]);
    field("LMI_TOUCH_TCS_IRQ_STATUS\n",t[1]);
    /* STATUS=1 is idle. Completed firmware requests retain TRIGGER/ENABLE;
     * clear them in vendor order before reusing the idle active TCS.
     */
    if(t[0x18/4]!=1)return 0;
    u32 old_irq=t[0],old_control=t[0x14/4];
    u32 old_wait=t[0x10/4],old_enable=t[0x1c/4];
    u32 old[9];
    for(int i=0;i<3;i++)for(int k=0;k<3;k++)old[i*3+k]=t[(0x30+20*i+4*k)/4];
    t[0x14/4]=old_control&~(1u<<24);fence();
    t[0x14/4]=old_control&~((1u<<24)|(1u<<16));fence();
    if(t[0x18/4]!=1)return 0;
    t[0x1c/4]=0;fence();
    t[0x08/4]=1;
    const u32 data[3]={1800,1,7};
    for(int i=0;i<3;i++) {
        t[(0x30+20*i)/4]=0x10108;
        t[(0x34+20*i)/4]=addr+4*i;
        t[(0x38+20*i)/4]=data[i];
    }
    t[0x10/4]=7;t[0x1c/4]=7;t[0]=old_irq|1;fence();
    t[0x14/4]=1u<<16;fence();t[0x14/4]=(1u<<16)|(1u<<24);fence();
    int done=0;
    for(int n=0;n<2000;n++) { if(t[1]&1){done=1;break;} pause_us(100); }
    field("LMI_TOUCH_LDOC1_VOTE_DONE\n",done);
    if(!done)return 0; /* Do not rewrite commands while transaction is pending. */
    int complete=1;
    for(int i=0;i<3;i++) {
        u32 status=t[(0x3c+20*i)/4];
        field("LMI_TOUCH_SUPPLY_COMMAND_STATUS\n",status);
        if((status&0x10100)!=0x10100)complete=0;
    }
    t[0x14/4]=1u<<16;fence();t[0x14/4]=0;fence();
    t[0x1c/4]=0;t[0x10/4]=0;t[2]=1;
    for(int i=0;i<3;i++)for(int k=0;k<3;k++)t[(0x30+20*i+4*k)/4]=old[i*3+k];
    t[0x10/4]=old_wait;t[0x1c/4]=old_enable;t[0]=old_irq;
    /* Never restore a set TRIGGER: that would replay firmware commands. */
    t[0x14/4]=old_control&~((1u<<24)|(1u<<16));fence();
    pause_us(20000);return complete;
}
__attribute__((section("__TEXT,__text")))
void lmi_touch_thread(void *unused,int result) {
    (void)unused; (void)result;
    struct bus b;
    const u32 pins[5]={36,37,38,39,72};
    u32 mode=0;
    boot_arg("lmi_touch",&mode,4);
    /* say why the driver stops, instead of returning in silence */
    lmi_touch_note("mode", mode);
    lmi_touch_note("cntfrq", lmi_touch_counter_frequency());
    /*
     * The very first line, before any gate: if this does not appear the thread
     * never ran. Its text carries the two numbers the gates below look at.
     */
    {
        char line[64];
        int n = 0;
        const char *p = "LMI-TOUCH start mode=";
        while (p[n]) { line[n] = p[n]; n++; }
        line[n++] = '0' + (mode % 10);
        p = " cntfrq=";
        for (int k = 0; p[k]; k++) { line[n++] = p[k]; }
        unsigned long long f = lmi_touch_counter_frequency();
        char tmp[20]; int c = 0;
        if (f == 0) tmp[c++] = '0';
        while (f) { tmp[c++] = '0' + (f % 10); f /= 10; }
        while (c) { line[n++] = tmp[--c]; }
        line[n] = 0;
        hakios_console_force_line(line);
    }
    if(mode<1 || mode>6){ log_line("LMI_TOUCH_REFUSED_MODE\n"); goto done; }
    if(!lmi_touch_timing_ready()){ log_line("LMI_TOUCH_REFUSED_TIMING\n"); goto done; }
    log_line("LMI_TOUCH_BEGIN\n");
    for(int i=0;i<5;i++) {
        b.pin[i]=(volatile u32 *)io_map(0xf500000ull+0x1000ull*pins[i],0x1000);
        /*
         * Say which block failed, not just that the driver stopped. io_map() answers 0
         * when the mapping is refused -- the io submap out of room, or the range not
         * allowed -- and on a phone there is no other way to tell that from a chip that
         * did not answer.
         */
        if(!b.pin[i]){ lmi_touch_note("map_fail_pin", pins[i]); log_line("LMI_TOUCH_MAP_FAILED\n"); goto done; }
        b.cfg[i]=b.pin[i][0]; b.io[i]=b.pin[i][1];
        { char label[24]; int n=0;
          const char *pre="pin"; for(;pre[n];n++)label[n]=pre[n];
          label[n++]='0'+(pins[i]/10)%10; label[n++]='0'+pins[i]%10; label[n]=0;
          lmi_touch_note(label, b.cfg[i]); }
    }
    if(mode>=3) {
        /* Xiaomi fts_power_source_ctrl + fts_reset_proc: GPIO72 enable,
         * reset38 low5ms/high. Leave PM8150A L1 at its inherited voltage.
         */
        log_line("LMI_TOUCH_GPIO_POWER_RESET\n");
        output(&b,2,0); output(&b,4,1); pause_us(20000);
        if(mode>=5) {
            int fed = supply();

            if (fed) {

            } else {
                log_line("LMI_TOUCH_SUPPLY_UNCONFIRMED\n");
                if(mode==6)mode=5; /* Unconfirmed power can never post events. */
            }
        }
        pause_us(5000); output(&b,2,1); pause_us(200000);
    }
    /*
     * GPIO39 is the panel's interrupt line, and the published driver never
     * touches it -- so level(&b,3) read whatever the pin happened to be, and the
     * poll loop had no way to learn that the panel had something for it.
     *
     * Configure it as a plain input with a pull-up: function 0 (GPIO), no output
     * driver, pull-up on, no strong pull. That is what the pin needs to report
     * the chip's open-drain interrupt.
     */
    {
        u32 irqcfg = b.cfg[3];

        irqcfg &= ~((15u << 2) | (1u << 9) | (7u << 6) | 3u);
        irqcfg |= (3u << 6);            /* pull-up */
        b.pin[3][0] = irqcfg;
        fence();
    }

    line(&b,0,1); line(&b,1,1);
    for(int i=0;i<5;i++) {
        field("LMI_TOUCH_ACTIVE_PIN\n",pins[i]);
        field("CFG\n",b.pin[i][0]); field("IO\n",b.pin[i][1]);
    }
    field("LMI_TOUCH_IDLE\n",level(&b,0)|(level(&b,1)<<1));
    u8 id=0,id2=0;
    int a=read_reg(&b,0xa3,&id,1),c=read_reg(&b,0x9f,&id2,1);
    lmi_touch_note("i2c_ack", (u32)(a|(c<<1)));
    lmi_touch_note("chip_id", ((u32)id<<8)|id2);
    if (a && c && id==0x54 && id2==0x52) {
        (void)lmi_shim_i2c_init(b.pin[0], b.pin[1]);
    }
    /*
     * Put the answer on the panel. The console is off by then, so this is the
     * only way to read it without a loader round trip: the top two lines say what
     * the driver found. FT3518 answers 5452; anything else here says which stage
     * failed.
     */
    {
        char line[80];
        int n = 0;
        const char *p = "LMI-TOUCH acks=";
        while (p[n]) { line[n] = p[n]; n++; }
        line[n++] = '0' + ((a|(c<<1)) & 7);
        p = " id=";
        for (int k = 0; p[k]; k++) { line[n++] = p[k]; }
        const char *hex = "0123456789abcdef";
        line[n++] = hex[(id >> 4) & 15]; line[n++] = hex[id & 15];
        line[n++] = hex[(id2 >> 4) & 15]; line[n++] = hex[id2 & 15];
        p = " mode=";
        for (int k = 0; p[k]; k++) { line[n++] = p[k]; }
        line[n++] = '0' + (mode % 10);
        line[n] = 0;
        hakios_console_force_line(line);
    }
#ifndef LMI_TOUCH_COMPACT_LOG
    if(a && c && id==0x54 && id2==0x52) {
        const u8 regs[]={0,1,2,3,4,5,6,0xa5,0xa6,0xa8,0x8f,0x91};
        for(u32 n=0;n<sizeof(regs);n++) {
            u8 value=0;
            int ok=read_reg(&b,regs[n],&value,1);
            field("LMI_TOUCH_SINGLE_REGISTER\n",((u32)regs[n]<<16)|((u32)ok<<8)|value);
        }
    }
#endif
    /*
     * The gate. FT3518 answers 0x5452 to these two reads; anything else -- no ack,
     * FF from an unpowered part, a different chip -- means the samples cannot be
     * trusted. Say which of those it was, because "no touch" and "wrong chip" look
     * the same on a screen with nothing on it.
     */
    if(!(a && c && id==0x54 && id2==0x52)) {
        log_line(a && c ? "LMI_TOUCH_ID_MISMATCH\n" : "LMI_TOUCH_NO_ACK\n");
    }
    if(a && c && id==0x54 && id2==0x52 && (mode==2 || mode==4 || mode==6)) {

        /*
         * Tell the panel to start reporting. Without this the report area stays
         * ff and the interrupt line stays idle: the chip is identified but not
         * scanning. Band 4 is drawn again from here when it takes the command,
         * so the difference between "identified" and "actually reporting" is
         * visible.
         */
        {
            int scanning = touch_start_scanning(&b);

            log_line(scanning ? "LMI_TOUCH_SCANNING\n" : "LMI_TOUCH_STANDBY\n");
        }
        log_line("LMI_TOUCH_READY\n");
        int irq_ok = lmi_shim_irq_init(b.pin[3]);
        u32 active=0,x[10]={0},y[10]={0},bad=0,reports=0;
        /* Bounded iteration count; native RAM return timer bounds boot runtime.
         * Polling errors stop the driver after 8 consecutive failures.
         */
        int first_sample=1;
        int was_off=0;
        /*
         * For as long as the phone is up, not 4000 polls.
         *
         * This was a bounded loop -- 4000 passes of 20 ms, eighty seconds -- from
         * when this driver was a bring-up probe whose job was to run a moment and
         * hand the log back. Left as it was, the thread fell out of the loop, tore
         * the controller down and called terminate(): the desktop kept running and
         * the touchscreen went dead a minute and a half after every boot, with no
         * error anywhere because nothing had failed.
         *
         * The way out is lmi_touch_budget_expired() below, which is armed by
         * loader_return_after and is not set on a normal run.
         */
        for(u64 tick=0;;tick++) {
            u8 data[63]; u32 next=0;
            /*
             * The budget, checked before any of the continues below.
             *
             * It used to be checked only at the bottom of the loop, which the
             * idle path ("no frame, no finger") and the two bad-frame paths
             * skip: with nothing touching the panel the check was never reached
             * and loader_return_after never took effect. Here it runs on every
             * pass, so the run ends when the loader asked for it and not when
             * somebody happens to put a finger down.
             */
            if (lmi_touch_budget_expired()) {
                log_line("LMI_TOUCH_BUDGET_UP\n");
                loader_return_now();
            }
            if (lmi_shim_screen_off()) {
                for(int f=0;f<10;f++)if(active&(1u<<f))touch_post(3,f,x[f],y[f]);
                active=0;
                was_off=1;
                pause_us(80000);
                continue;
            }
            if (was_off) {
                was_off=0;
                pause_us(120000);
                {
                    u8 wid=0, wid2=0;
                    int wa=read_reg(&b,0xA3,&wid,1);
                    int wc=read_reg(&b,0x9F,&wid2,1);
                    if (!(wa && wc && wid==0x54 && wid2==0x52) && mode>=3) {
                        output(&b,2,0); pause_us(5000);
                        output(&b,2,1); pause_us(150000);
                    }
                    int sc = touch_start_scanning(&b);
                    log_line(sc ? "LMI_TOUCH_RESUME_SCANNING\n" : "LMI_TOUCH_RESUME_STANDBY\n");
                }
            }
            /* Read the 3-byte header first. Avoid a 63-byte bit-banged
             * transfer when no valid frame exists, preserving startup CPU.
             */
            u64 rd_t0 = lmi_touch_counter();
            int rd_bytes = active ? 63 : 3;
            if(!read_reg(&b,0,data,rd_bytes)) {
                if(!bad)log_line("LMI_TOUCH_REPORT_READ_FAILED\n");
                /*
                 * Keep polling through a run of failed reads.
                 *
                 * The controller answers nothing while it is busy, and a
                 * sixty-four-deep run of that used to end the thread for good --
                 * a transient that cost the touchscreen until the next reboot.
                 * The count is still kept (the first failure is logged, and
                 * max_valid still reports what the panel said) but it no longer
                 * ends anything; resetting it here means the run has to be
                 * continuous to be counted at all.
                 */
                if(++bad>=64)bad=0; pause_us(20000); continue;
            }
#ifdef LMI_TOUCH_SMP
            smp_touch_poll(data,(u32)tick);
#endif
            /*
             * What the panel actually answers, drawn where nothing else is.
             *
             * The rows below 1900 are empty (the stage bands stop at 1755), so
             * these three strips cannot be covered by anything else -- the
             * earlier attempt put them at 1500 and 1600, right underneath the
             * colour bands, and the two overwrote each other until neither could
             * be read.
             *
             *   y=2000  the report header's contact count, live (0..15).
             *           Fifteen lit means the header reads ff: the panel's
             *           report area is not valid, which the driver rejects.
             *   y=2100  one block when the IRQ line (gpio 39) is low, i.e. the
             *           panel is saying it has something for us.
             *   y=2200  the largest contact count in 1..10 seen so far: a real
             *           report, as opposed to 0 or ff.
             */
            {
                static u32 max_valid;
                u32 count = (u32)(data[2] & 15);

                if (count >= 1 && count <= 10 && count > max_valid) {
                    max_valid = count;
                }
                static int blocks_checked, draw_blocks;
                if (!blocks_checked) {
                    u32 v = 0;
                    blocks_checked = 1;
                    draw_blocks = boot_arg("lmi_touch_blocks", &v, sizeof(v)) && v != 0;
                }
                if (draw_blocks && (tick & 31) == 0) {
                    hakios_blocks(count, 1800);
                    hakios_blocks((u32)(level(&b, 3) == 0 ? 1 : 0), 1880);
                    hakios_blocks(max_valid, 1960);
                    hakios_blocks(hakios_touch_opens > 15 ? 15 : hakios_touch_opens, 2040);
                    hakios_blocks(hakios_touch_reads > 15 ? 15 : hakios_touch_reads, 2120);
                    hakios_blocks(hakios_inject_progress > 15 ? 15 : hakios_inject_progress, 2200);
                }
            }
#ifndef LMI_TOUCH_COMPACT_LOG
            if(tick%100==0) {
                field("LMI_TOUCH_POLL\n",tick);
                field("LMI_TOUCH_IRQ_HEADER\n",((u32)level(&b,3)<<24)|((u32)data[0]<<16)|((u32)data[1]<<8)|data[2]);
                const u8 status_regs[]={0xa5,0xa6,0xb4,0xd0};
                for(int n=0;n<4;n++) {
                    u8 value=0;int ok=read_reg(&b,status_regs[n],&value,1);
                    field("LMI_TOUCH_RUNTIME_STATUS\n",((u32)status_regs[n]<<16)|((u32)ok<<8)|value);
                }
            }
#endif
            /* While active, read the whole report in one transfer. FT3518
             * release records have count zero but retain the final position.
             * Only an idle count-zero header can skip reading the slots.
             */
            if(!(data[2]&15) && !active) {
                bad=0;
                if (irq_ok && level(&b,3)!=0) { lmi_shim_irq_wait(100000); }
                else { pause_us(level(&b,3)==0?2000:15000); }
                continue;
            }
            /* Cold-boot report area reads FF with correct runtime ID/FW/vendor.
             * Vendor reads only on IRQ; FF may persist until the first touch.
             * Polling must wait, not exit before the desktop.
             */
            if((data[2]&15)>10) {
                bad=0;
                if (irq_ok && level(&b,3)!=0) { lmi_shim_irq_wait(50000); }
                else { pause_us(level(&b,3)==0?4000:25000); }
                continue;
            }
            if((!active && !read_reg(&b,0,data,63)) || (data[2]&15)>10) {
                pause_us(10000);continue;
            }
            int valid=1;
            for(int k=0;k<10;k++) {
                int o=3+6*k, finger=data[o+2]>>4,ev=data[o]>>6;
                if(finger>=10)break;
                if((data[2]&15) && (ev==0 || ev==2)) {
                    if(!(data[2]&15) || (next&(1u<<finger))) { valid=0; break; }
                    next|=1u<<finger;
                }
            }
            if(!valid) { if(++bad>=8)bad=0; pause_us(20000); continue; }   /* a bad frame is a bad frame, not an exit */
            bad=0;
            for(int k=0;k<10;k++) {
                int o=3+6*k,f=data[o+2]>>4,ev=data[o]>>6;
                if(f>=10)break;
                if(((data[2]&15) && (ev==0 || ev==2)) || (ev==1 && (active&(1u<<f)))) {
                    x[f]=scale(((data[o]&15)<<8)|data[o+1],1079);
                    y[f]=scale(((data[o+2]&15)<<8)|data[o+3],2399);
                    if(ev!=1)touch_post(active&(1u<<f)?2:1,f,x[f],y[f]);
                    if(reports++<12) { field("LMI_TOUCH_SAMPLE\n",f); field("X\n",x[f]);field("Y\n",y[f]); }
                }
            }
            for(int f=0;f<10;f++)if((active&~next)&(1u<<f))touch_post(3,f,x[f],y[f]);
            active=next;
            if (active && irq_ok) {
                /* Wait briefly if IRQ stays low, otherwise block until next hardware IRQ frame. */
                if (level(&b,3)==0) pause_us(11500);
                else lmi_shim_irq_wait(14000);
            } else {
                pause_us(active?8000:4000);
            }
            /*
             * End the run from here if the loader asked for it.
             *
             * The loader's own timer (loader_return_after) went through
             * thread_call, and on this port that call never arrived -- the touch
             * thread's polling kept the CPUs busy enough that the driver came up,
             * ran, and then sat there with no way to read its log. This loop is
             * already running every 20 ms, so it is a place that is certain to be
             * reached; when the budget is up it hands control back the same way
             * the timer would have.
             */
            if (lmi_touch_budget_expired()) {
                log_line("LMI_TOUCH_BUDGET_UP\n");
                loader_return_now();
            }
        }
        for(int f=0;f<10;f++)if(active&(1u<<f))touch_post(3,f,x[f],y[f]);
        field("LMI_TOUCH_REPORTS\n",reports);
    }
    for(int i=0;i<5;i++) {
        if(i==3 || (i>=2 && mode<3))continue;
        b.pin[i][1]=b.io[i]&2; b.pin[i][0]=b.cfg[i]; fence();
    }
    log_line("LMI_TOUCH_END\n");
done:
    /* one line that always appears, so a silent stop cannot be mistaken for a hang */
    lmi_touch_note("done", 1);
    log_line("LMI_TOUCH_DONE\n");
    terminate(current_thread());
}
