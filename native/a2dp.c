/* Classic Bluetooth Basic Mode L2CAP, AVDTP audio source and boot HID host.
 * All USB input is bounded, including HCI and L2CAP fragmentation. */
#include "a2dp.h"
#include "bt_sbc.h"
#include "bt_sdp.h"
#include <string.h>

enum { SIGNAL_CID=1, AV_PSM=0x19, SIGNAL=0, MEDIA=1, SDP=2, CHANNEL_COUNT=3, LOCAL=0x40,
       MTU=672, PACKETS=8, PCM_FRAMES=4096, NO_LINK=0xffff };
enum phase { OFF, OPEN_SIGNAL, DISCOVER, CAPABILITIES, CONFIGURE, OPEN,
             OPEN_MEDIA, START, STREAM, HID_CONTROL, HID_INTERRUPT, HID_PROTOCOL, HID_ACTIVE, FAILED };
struct channel {
    uint16_t remote, mtu;
    uint8_t connect_id, config_id, sent_config, received_config, open;
};
struct queued { uint16_t length; uint8_t bytes[MTU+4]; };

static struct {
    enum phase phase;
    uint16_t handle, outstanding, mtu_acl, credits, max_credits;
    uint8_t signal_id, label, last_signal, seid, candidates[16], candidate_count;
    uint8_t pool, min_pool, max_pool;
    struct channel channel[CHANNEL_COUNT];
    struct queued tx[PACKETS];
    unsigned head, count, offset;
    uint8_t usb[1028], sdu[MTU+4];
    unsigned usb_used, usb_want, sdu_used, sdu_want;
    uint16_t seq; uint32_t timestamp;
    int16_t pcm[PCM_FRAMES*2];
    unsigned pcm_start, pcm_count, tone_left, tone_phase, flush;
    unsigned waiting_ticks, credit_ticks, last_clock, budget, clock_valid;
    uint8_t hid_kind, hid_passive, unplugged, modifiers, keys[6], buttons;
    int16_t dx, dy;
} bt = { .handle = NO_LINK };

static unsigned get16(const uint8_t *p) { return p[0] | ((unsigned)p[1]<<8); }
static void put16(uint8_t *p, unsigned v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void be32(uint8_t *p,uint32_t v) { p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v; }
static void fail(void) { bt.phase=FAILED; bt.count=bt.offset=bt.pcm_count=bt.tone_left=0; }

static void reset(unsigned keep_buffers) {
    unsigned mtu=bt.mtu_acl, credits=bt.max_credits;
    memset(&bt,0,sizeof(bt)); bt.handle=NO_LINK;
    if (keep_buffers) { bt.mtu_acl=mtu; bt.credits=bt.max_credits=credits; }
    zos_sbc_reset(); zos_bt_sdp_reset();
}
static void queue(unsigned cid,const uint8_t *data,unsigned len) {
    if (len>MTU || bt.count==PACKETS) { fail(); return; }
    struct queued *q=&bt.tx[(bt.head+bt.count++)%PACKETS];
    q->length=len+4; put16(q->bytes,len); put16(q->bytes+2,cid);
    memcpy(q->bytes+4,data,len);
}
static unsigned next_id(void) { if (++bt.signal_id==0) ++bt.signal_id; return bt.signal_id; }
static void signal(unsigned cmd,unsigned id,const uint8_t *data,unsigned len) {
    uint8_t out[80];
    if (!id || len>sizeof(out)-4) { fail(); return; }
    out[0]=cmd; out[1]=id; put16(out+2,len);
    memcpy(out+4,data,len); queue(SIGNAL_CID,out,len+4);
}
static int cid_used(unsigned remote) {
    for (unsigned i=0;i<CHANNEL_COUNT;i++) if (bt.channel[i].remote==remote) return 1;
    return 0;
}
static void request_config(unsigned i,unsigned remote) {
    struct channel *c=&bt.channel[i]; uint8_t req[8]={0,0,0,0,1,2,0,0};
    c->remote=remote; c->config_id=next_id(); put16(req,remote); put16(req+6,MTU);
    signal(4,c->config_id,req,sizeof(req));
}
static void connect_channel(unsigned i) {
    struct channel *c=&bt.channel[i]; uint8_t req[4];
    c->connect_id=next_id(); c->mtu=MTU;
    unsigned psm=bt.hid_kind ? (i==SIGNAL ? 0x11 : 0x13) : AV_PSM;
    put16(req,psm); put16(req+2,LOCAL+i);
    signal(2,c->connect_id,req,sizeof(req));
}
static void av_command(enum phase phase,unsigned sig,const uint8_t *args,unsigned len) {
    uint8_t out[32]; bt.label=(bt.label+1)&15; bt.last_signal=sig;
    bt.phase=phase; bt.waiting_ticks=0;
    out[0]=bt.label<<4; out[1]=sig;
    if (len) memcpy(out+2,args,len);
    queue(bt.channel[SIGNAL].remote,out,len+2);
}
static void configured(unsigned i) {
    struct channel *c=&bt.channel[i];
    if (c->open || !c->received_config || !c->sent_config) return;
    c->open=1; uint8_t seid=bt.seid<<2;
    if (i==SIGNAL && bt.phase==HID_CONTROL) {
        bt.phase=HID_INTERRUPT; bt.waiting_ticks=0;
        if (!bt.hid_passive) connect_channel(MEDIA);
    } else if (i==MEDIA && bt.phase==HID_INTERRUPT) {
        const uint8_t boot=0x70; /* SET_PROTOCOL (Boot). */
        bt.phase=HID_PROTOCOL; bt.waiting_ticks=0;
        queue(bt.channel[SIGNAL].remote,&boot,1);
    } else if (i==SIGNAL && bt.phase==OPEN_SIGNAL) av_command(DISCOVER,1,0,0);
    else if (i==MEDIA && bt.phase==OPEN_MEDIA) {
        if (c->mtu<13+12+2*bt.pool) { fail(); return; }
        av_command(START,7,&seid,1);
    }
}
static void config_request(unsigned i,unsigned id,const uint8_t *p,unsigned len) {
    struct channel *c=&bt.channel[i]; uint8_t reply[64]={0}; unsigned result=0, size=6;
    if (!c->remote) return;
    put16(reply,c->remote);
    if (get16(p+2)) { fail(); return; } /* bounded basic-mode options, no continuation */
    for (unsigned k=4; k<len;) {
        if (len-k<2 || p[k+1]>len-k-2) { fail(); return; }
        unsigned n=p[k+1], type=p[k]&127;
        if (type==1 && n==2) {
            unsigned mtu=get16(p+k+2);
            if (mtu<48) {
                result=1; reply[6]=1; reply[7]=2; put16(reply+8,48); size=10; break;
            }
            c->mtu=mtu>MTU?MTU:mtu;
        } else if (!(p[k]&128) && type!=2) {
            if (n+2>sizeof(reply)-6) { fail(); return; }
            result=3; memcpy(reply+6,p+k,n+2); size=n+8; break;
        }
        k+=2+n;
    }
    put16(reply+4,result); signal(5,id,reply,size);
    if (!result) { c->received_config=1; configured(i); }
}
static void l2_signals(const uint8_t *p,unsigned len) {
    while (len>=4 && bt.phase!=FAILED) {
        unsigned cmd=p[0], id=p[1], n=get16(p+2);
        p+=4; len-=4;
        if (!id || n>len) return;
        unsigned first=n>=2?get16(p):0, second=n>=4?get16(p+2):0;
        if (cmd==3 && n==8 && second>=LOCAL && second<LOCAL+2) {
            unsigned i=second-LOCAL; struct channel *c=&bt.channel[i];
            if (id==c->connect_id && !c->remote) {
                unsigned result=get16(p+4);
                if (result!=1) {
                    if (result || first<0x40 || cid_used(first)) { fail(); return; }
                    request_config(i,first);
                }
            }
        } else if (cmd==4 && n>=4 && first>=LOCAL && first<LOCAL+CHANNEL_COUNT) {
            config_request(first-LOCAL,id,p,n);
        } else if (cmd==5 && n>=6 && first>=LOCAL && first<LOCAL+CHANNEL_COUNT) {
            unsigned i=first-LOCAL; struct channel *c=&bt.channel[i];
            if (id==c->config_id && c->remote && !second) {
                if (get16(p+4)) { fail(); return; }
                c->sent_config=1; configured(i);
            }
        } else if (cmd==8 && n<=48) {
            signal(9,id,p,n);
        } else if (cmd==10 && n==2) {
            uint8_t resp[12]={0}; put16(resp,first);
            unsigned size=4;
            if (first==1) { size=6; put16(resp+4,MTU); }
            else if (first==2) size=8;
            else if (first==3) { size=12; resp[4]=2; }
            else put16(resp+2,1);
            signal(11,id,resp,size);
        } else if (cmd==2 && n==4) {
            uint8_t resp[8]={0}; put16(resp+2,second);
            unsigned i=SDP, result=0;
            if (first==0x11 && bt.hid_kind && bt.phase==HID_CONTROL) i=SIGNAL;
            else if (first==0x13 && bt.hid_kind && bt.phase==HID_INTERRUPT) i=MEDIA;
            else if (first!=1) result=2;
            if (!result) result=second<0x40?6:cid_used(second)?7:
                (bt.channel[i].remote || bt.channel[i].connect_id)?4:0;
            put16(resp+4,result);
            if (!result) { put16(resp,LOCAL+i); bt.channel[i].mtu=MTU; }
            signal(3,id,resp,sizeof(resp));
            if (!result) request_config(i,second);
        } else if (cmd==6 && n==4 && first>=LOCAL && first<LOCAL+CHANNEL_COUNT && bt.channel[first-LOCAL].remote==second) {
            if (first==LOCAL+SDP) {
                memset(&bt.channel[SDP],0,sizeof(struct channel)); zos_bt_sdp_reset();
            } else fail();
            signal(7,id,p,4);
        } else if (cmd==1) {
            for (unsigned i=0;i<2;i++) {
                if (id==bt.channel[i].connect_id || id==bt.channel[i].config_id) fail();
            }
        } else if ((cmd&1)==0 && cmd!=4 && cmd!=6) {
            uint8_t reason[2]={0}; signal(1,id,reason,2);
        }
        p+=n; len-=n;
    }
}
static void next_candidate(void) {
    if (!bt.candidate_count) { fail(); return; }
    bt.seid=bt.candidates[--bt.candidate_count];
    uint8_t seid=bt.seid<<2;
    av_command(CAPABILITIES,2,&seid,1);
}
static void av_response(const uint8_t *p,unsigned n) {
    if (n<2) return;
    unsigned tag=p[0]>>4, kind=p[0]&3, sig=p[1]&63;
    if (p[0]&12) { fail(); return; } /* single signaling packets */
    if (kind==0) {
        if (sig==1 && n==2) {
            uint8_t rep[]={ (uint8_t)((tag<<4)|2),1, (uint8_t)(4|(bt.phase>=OPEN && bt.phase<=STREAM?2:0)),0 };
            queue(bt.channel[SIGNAL].remote,rep,sizeof(rep));
        } else if ((sig==2 || sig==12) && n==3 && p[2]==4) {
            uint8_t rep[]={ (uint8_t)((tag<<4)|2),(uint8_t)sig,1,0,7,6,0,0,0x12,0x15,2,53 };
            queue(bt.channel[SIGNAL].remote,rep,sizeof(rep));
        } else if ((sig==8 || sig==10) && n==3 && p[2]==4) {
            uint8_t rep[]={(uint8_t)((tag<<4)|2),(uint8_t)sig}; fail(); queue(bt.channel[SIGNAL].remote,rep,2);
        } else {
            uint8_t rep[]={(uint8_t)((tag<<4)|3),(uint8_t)sig,0x31};
            queue(bt.channel[SIGNAL].remote,rep,sizeof(rep));
        }
        return;
    }
    if (tag!=bt.label || sig!=bt.last_signal) return;
    if (kind!=2) { if (bt.phase==CAPABILITIES) next_candidate(); else fail(); return; }
    p+=2; n-=2;
    if (bt.phase==DISCOVER) {
        if (n%2) { fail(); return; }
        for (unsigned i=0;i<n && bt.candidate_count<16;i+=2) {
            if ((p[i]&2)==0 && (p[i]>>2)>0 && (p[i]>>2)<63 && (p[i+1]&0xf8)==8)
                bt.candidates[bt.candidate_count++]=p[i]>>2;
        }
        next_candidate();
    } else if (bt.phase==CAPABILITIES) {
        unsigned min=0,max=0, transport=0;
        for (unsigned i=0;i<n;) {
            if (n-i<2 || p[i+1]>n-i-2) { fail(); return; }
            const uint8_t *v=p+i+2; unsigned len=p[i+1];
            if (p[i]==1 && !len) transport=1;
            if (p[i]==7 && len==6 && !v[0] && !v[1] && (v[2]&0x12)==0x12 &&
                (v[3]&0x15)==0x15 && v[4]>=2 && v[4]<=53 && v[5]>=v[4]) {
                min=v[4]; max=v[5]>53?53:v[5];
            }
            i+=2+len;
        }
        if (!min || !transport) { next_candidate(); return; }
        bt.min_pool=min; bt.max_pool=max; bt.pool=max<35?max:35;
        if (bt.pool<min) bt.pool=min;
        uint8_t req[]={ (uint8_t)(bt.seid<<2),4,1,0,7,6,0,0,0x12,0x15,(uint8_t)min,(uint8_t)max };
        av_command(CONFIGURE,3,req,sizeof(req));
    } else if (bt.phase==CONFIGURE && !n) {
        uint8_t seid=bt.seid<<2; av_command(OPEN,6,&seid,1);
    } else if (bt.phase==OPEN && !n) {
        bt.phase=OPEN_MEDIA; bt.waiting_ticks=0; connect_channel(MEDIA);
    } else if (bt.phase==START && !n) {
        bt.phase=STREAM; bt.waiting_ticks=0;
    }
}
static int16_t motion(int value) {
    return value < -2048 ? -2048 : value > 2047 ? 2047 : (int16_t)value;
}
static void hid_input(const uint8_t *p,unsigned size) {
    if (size<2 || p[0]!=0xa1) return; /* DATA, input report, interrupt channel */
    if ((bt.hid_kind & 1) && p[1]==1 && size==10) {
        bt.modifiers=p[2];
        for (unsigned i=4;i<10;i++) if (p[i] && p[i]<=3) return; /* rollover */
        memcpy(bt.keys,p+4,sizeof(bt.keys));
    } else if ((bt.hid_kind & 2) && p[1]==2 && size>=5 && size<=10) {
        bt.buttons=p[2]&7;
        bt.dx=motion(bt.dx+(int8_t)p[3]); bt.dy=motion(bt.dy+(int8_t)p[4]);
    }
}
static void acl_input(const uint8_t *packet,unsigned len) {
    unsigned h=get16(packet), pb=(h>>12)&3;
    if ((h&0xfff)!=bt.handle || (h>>14) || bt.phase==OFF || bt.phase==FAILED) return;
    const uint8_t *p=packet+4; len-=4;
    if (pb==0 || pb==2) {
        bt.sdu_used=bt.sdu_want=0;
        if (len<4 || get16(p)>MTU) return;
        bt.sdu_want=4+get16(p);
    } else if (pb!=1 || !bt.sdu_want) return;
    if (len>bt.sdu_want-bt.sdu_used) { bt.sdu_used=bt.sdu_want=0; return; }
    memcpy(bt.sdu+bt.sdu_used,p,len); bt.sdu_used+=len;
    if (bt.sdu_used==bt.sdu_want) {
        unsigned cid=get16(bt.sdu+2), size=bt.sdu_want-4;
        bt.sdu_used=bt.sdu_want=0;
        if (cid==SIGNAL_CID) l2_signals(bt.sdu+4,size);
        else if (cid==LOCAL && bt.channel[SIGNAL].open) {
            if (!bt.hid_kind) av_response(bt.sdu+4,size);
            else if (bt.phase==HID_PROTOCOL && size==1 && !(bt.sdu[4] & 0xf0)) {
                if (bt.sdu[4]==0) bt.phase=HID_ACTIVE; else fail();
            } else if (size==1 && bt.sdu[4]==0x15) { bt.unplugged=1; fail(); }
        } else if (cid==LOCAL+MEDIA && bt.phase==HID_ACTIVE && bt.channel[MEDIA].open)
            hid_input(bt.sdu+4,size);
        else if (cid==LOCAL+SDP && bt.channel[SDP].open) {
            uint8_t reply[MTU];
            unsigned n=zos_bt_sdp_reply(bt.sdu+4,size,reply,bt.channel[SDP].mtu);
            if (n) queue(bt.channel[SDP].remote,reply,n);
        }
    }
}
static void usb_input(const uint8_t *p,unsigned len) {
    while (len) {
        if (!bt.usb_want) bt.usb_want=4;
        unsigned copy=bt.usb_want-bt.usb_used;
        if (copy>len) copy=len;
        memcpy(bt.usb+bt.usb_used,p,copy); bt.usb_used+=copy; p+=copy; len-=copy;
        if (bt.usb_used==4 && bt.usb_want==4) {
            unsigned payload=get16(bt.usb+2);
            if (payload>sizeof(bt.usb)-4) { fail(); return; }
            bt.usb_want=payload+4;
        }
        if (bt.usb_used==bt.usb_want) {
            acl_input(bt.usb,bt.usb_used); bt.usb_used=bt.usb_want=0;
        }
    }
}
static unsigned output(uint8_t *out,unsigned cap) {
    if (!bt.count || !bt.credits || cap<=4 || !bt.mtu_acl) return 0;
    struct queued *q=&bt.tx[bt.head];
    unsigned n=q->length-bt.offset;
    if (n>bt.mtu_acl) n=bt.mtu_acl;
    if (n>cap-4) n=cap-4;
    put16(out,bt.handle|(bt.offset?0x1000:0x2000)); put16(out+2,n);
    memcpy(out+4,q->bytes+bt.offset,n);
    bt.offset+=n; --bt.credits; ++bt.outstanding;
    if (bt.offset==q->length) { bt.offset=0; --bt.count; bt.head=(bt.head+1)%PACKETS; }
    return n+4;
}
static unsigned media_packet(unsigned budget) {
    if (bt.phase!=STREAM || bt.count>=PACKETS-2) return 0;
    unsigned available=bt.tone_left?bt.tone_left:(bt.pcm_count+ (bt.flush?127:0))/128;
    unsigned frame_bytes=12+2*bt.pool;
    unsigned frames=(bt.channel[MEDIA].mtu-13)/frame_bytes;
    if (frames>15) frames=15;
    if (frames>budget/128) frames=budget/128;
    if (frames>available) frames=available;
    if (!frames) return 0;
    uint8_t p[MTU]; unsigned n=13;
    p[0]=0x80; p[1]=96; p[2]=bt.seq>>8; p[3]=bt.seq++;
    be32(p+4,bt.timestamp); be32(p+8,0x5a4f5301); p[12]=frames;
    for (unsigned f=0;f<frames;f++) {
        int16_t block[256]={0};
        if (bt.tone_left) {
            for (unsigned j=0;j<128;j++) {
                unsigned phase=bt.tone_phase++ & 63;
                block[2*j]=block[2*j+1]=(int16_t)((phase<32?(int)phase-16:48-(int)phase)*96);
            }
            --bt.tone_left;
        } else {
            unsigned count=bt.pcm_count<128?bt.pcm_count:128;
            for (unsigned j=0;j<count;j++) {
                unsigned idx=bt.pcm_start;
                block[2*j]=bt.pcm[2*idx]; block[2*j+1]=bt.pcm[2*idx+1];
                bt.pcm_start=(idx+1)%PCM_FRAMES;
            }
            bt.pcm_count-=count;
        }
        if (zos_sbc_encode(block,p+n,bt.pool)!=frame_bytes) { fail(); return 0; }
        n+=frame_bytes; bt.timestamp+=128;
    }
    queue(bt.channel[MEDIA].remote,p,n);
    return frames*128;
}
/* xHCI MFINDEX wraps every 2.048s. One microframe is six stereo frames.
 * A bounded lead absorbs GUI frame jitter; credit flow controls every fragment. */
static void media_tick(unsigned clock) {
    if (bt.phase!=STREAM) return;
    unsigned elapsed=(clock-bt.last_clock)&0x3fff;
    bt.last_clock=clock;
    if (!bt.clock_valid || (!bt.pcm_count && !bt.tone_left)) {
        bt.budget=1536; bt.clock_valid=1;
    } else {
        unsigned budget=bt.budget+elapsed*6;
        bt.budget=budget>3072?3072:budget;
    }
    while (bt.budget>=128) {
        unsigned used=media_packet(bt.budget);
        if (!used) break;
        bt.budget-=used;
    }
}

uint32_t zos_a2dp_pcm(unsigned op,const int16_t *samples,unsigned frames) {
    if (bt.phase!=STREAM) return 0;
    if (!op) return 1;
    if (op==3) { bt.pcm_count=bt.pcm_start=bt.flush=0; return 0; }
    if (op==2) { bt.flush=1; return bt.pcm_count || bt.count || bt.outstanding || bt.tone_left; }
    if (op!=1 || !samples || bt.tone_left) return 0;
    if (frames>PCM_FRAMES-bt.pcm_count) frames=PCM_FRAMES-bt.pcm_count;
    unsigned pos=(bt.pcm_start+bt.pcm_count)%PCM_FRAMES;
    unsigned first=PCM_FRAMES-pos;
    if (first>frames) first=frames;
    memcpy(bt.pcm+2*pos,samples,4*first);
    memcpy(bt.pcm,samples+2*first,4*(frames-first));
    bt.pcm_count+=frames; bt.flush=0;
    return frames;
}
uint32_t zos_a2dp(uint32_t op,uintptr_t ptr,uint32_t value) {
    switch (op) {
    case BT_RESET: reset(0); break;
    case BT_LINK:
        if (bt.handle!=value) {
            reset(1);
            if (value<0xf00 && bt.credits && bt.mtu_acl>=8) {
                bt.handle=value; bt.hid_kind=ptr & 3; bt.hid_passive=bt.hid_kind && (ptr & 4);
                bt.phase=bt.hid_kind?HID_CONTROL:OPEN_SIGNAL;
                if (!bt.hid_passive) connect_channel(SIGNAL);
            }
        }
        break;
    case BT_BUFFERS:
        bt.mtu_acl=ptr>1024?1024:(unsigned)ptr;
        bt.max_credits=value>16?16:value;
        bt.credits=bt.max_credits>bt.outstanding?bt.max_credits-bt.outstanding:0; break;
    case BT_CREDITS:
        if (ptr==bt.handle) {
            if (value>bt.outstanding) value=bt.outstanding;
            bt.credits+=value; bt.outstanding-=value;
            if (value) bt.credit_ticks=0;
        }
        break;
    case BT_INPUT: if (ptr && value<=2048 && bt.phase!=FAILED) usb_input((const uint8_t *)ptr,value); break;
    case BT_OUTPUT: if (ptr) return output((uint8_t *)ptr,value); break;
    case BT_TICK:
        if (bt.phase>OFF && bt.phase<STREAM && ++bt.waiting_ticks>800) fail();
        if (bt.phase>=HID_CONTROL && bt.phase<=HID_PROTOCOL) {
            ++bt.waiting_ticks;
            if (bt.hid_passive && bt.waiting_ticks>=120 && bt.phase!=HID_PROTOCOL) {
                unsigned i=bt.phase==HID_CONTROL?SIGNAL:MEDIA;
                if (!bt.channel[i].remote && !bt.channel[i].connect_id) {
                    bt.hid_passive=0; bt.waiting_ticks=0; connect_channel(i);
                }
            }
            if (bt.waiting_ticks>800) fail();
        }
        if (bt.outstanding && ++bt.credit_ticks>800) fail();
        media_tick(value); break;
    case BT_STATE: return bt.phase==FAILED?3:bt.phase==STREAM?2:bt.phase!=OFF;
    case BT_TONE:
        if (bt.phase==STREAM && !bt.pcm_count && !bt.tone_left) { bt.tone_left=150; bt.tone_phase=0; return 1; }
        break;
    case BT_FAULT: fail(); break;
    case BT_PLAYING:
        return bt.phase==STREAM && (bt.tone_left || bt.pcm_count || bt.count || bt.outstanding);
    case BT_PUMP: media_tick(value); break;
    case BT_HID_READY: return bt.phase==HID_ACTIVE?bt.hid_kind:0;
    case BT_HID_UNPLUG: {
        unsigned pending=bt.unplugged;
        bt.unplugged=0;
        return pending;
    }
    case BT_HID_KEY:
        if (bt.phase!=HID_ACTIVE || !(bt.hid_kind&1) || !value || value>255) return 0;
        if (value>=0xe0 && value<=0xe7) return (bt.modifiers>>(value-0xe0))&1;
        for (unsigned i=0;i<sizeof(bt.keys);i++) if (bt.keys[i]==value) return 1;
        break;
    case BT_HID_POINTER:
        if (bt.phase==HID_ACTIVE && (bt.hid_kind&2)) {
            uint32_t packed=0x80000000u | (uint32_t)bt.buttons<<24 |
                ((uint32_t)bt.dy&0xfff)<<12 | ((uint32_t)bt.dx&0xfff);
            bt.dx=bt.dy=0;
            return packed;
        }
        break;
    }
    return 0;
}
