/* Integer-only, shared by the lmi display worker and the host regression test.
 * Adapt relative to the last requested panel level so a dimming fade stays dim. */
struct lmi_ambient {
    uint32_t last_seq, filtered, baseline, manual_epoch;
    uint64_t at, last_tick, hold_until;
    bool active, have;
};
static uint32_t lmi_gain(uint32_t ml)
{
    static const uint32_t x[]={0,5000,50000,200000,800000,5000000,30000000};
    static const uint32_t y[]={600,670,850,1000,1390,1920,2300};
    for(unsigned i=1;i<sizeof(x)/sizeof(x[0]);i++) {
        if(ml<=x[i]) return y[i-1]+(uint32_t)((uint64_t)(ml-x[i-1])*(y[i]-y[i-1])/(x[i]-x[i-1]));
    }
    return 2300;
}
static uint32_t lmi_next_level(struct lmi_ambient *s, uint64_t now, bool active,
    uint32_t actual, uint32_t epoch, uint32_t seq, int ml)
{
    if (!active || actual<48 || actual>2047) {
        s->active=false; s->have=false; s->last_seq=seq; return actual;
    }
    if (!s->active || epoch!=s->manual_epoch) {
        bool manual=s->active;
        s->active=true; s->manual_epoch=epoch; s->baseline=actual;
        s->have=false; s->hold_until=now+(manual?15000000ull:1200000ull);
        if(manual) s->last_seq=seq;
    }
    if (ml<0 || ml>200000000 || !seq) { s->have=false;return actual; }
    if (s->last_seq!=seq) {
        s->last_seq=seq;
        s->filtered=(!s->have || now-s->at>5000000ull) ? (uint32_t)ml :
            (uint32_t)((3ull*s->filtered+(uint32_t)ml)/4);
        s->have=true;s->at=now;
    }
    if (!s->have || now<s->hold_until || now-s->at>5000000ull || now-s->last_tick<180000ull) return actual;
    s->last_tick=now;
    uint32_t target=(s->baseline*lmi_gain(s->filtered)+500)/1000;
    if(target<48)target=48;
    if(target>2047)target=2047;
    uint32_t band=actual/32+2, step=actual/20+2;
    if(target>actual+band) return target-actual>step ? actual+step : target;
    if(actual>target+band) return actual-target>step ? actual-step : target;
    return actual;
}
