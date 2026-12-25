/* vidcat - read-only RTSP server for the osaio/gv_ipc "mdq" shared-memory video
 * ring on the Anyka AK3918AV130 (Wolfang WS03).
 *
 * Attaches ipc's SysV shm segment READ-ONLY, walks the lock-free byte ring to
 * pull already-encoded H.264 access units (no re-encode), and serves them as
 * RTSP (RTP/AVP over the RTSP TCP connection, interleaved).  go2rtc / VLC / ffmpeg
 * pull it like any other rtsp:// camera.  Never takes the segment mutex, never
 * creates the segment, never touches ipc.
 *
 * Layout spec: restreamer/shm-layout.md (this repo)
 *
 *   usage: vidcat <num> <port>
 *     num  0 = main/HD H.264 (ftok("/",1)), 1 = SD (ftok("/",2))
 *   RTSP url served:  rtsp://<cam>:<port>/   (any path accepted)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define HDR            0x5C
#define OFF_PROJ       0x24
#define OFF_CAP        0x28
#define OFF_USER       0x2C
#define OFF_OLDSEQ     0x48
#define OFF_OLDPOS     0x54
#define OFF_FLIMIT     0x58
#define MAXFRAME       0x40000
#define REC_OVERHEAD   9
#define INFO_SZ        16

#define MAX_PAYLOAD    1400
#define RTP_PT         96
#define RTP_CLK        90000u

enum { R_OK_=0, R_EMPTY=1, R_OVER=2, R_CORR=3 };

static volatile uint8_t *base;
static uint32_t cap;
static int proj, g_num, shmid;

#define BARRIER() __asm__ __volatile__("" ::: "memory")

static uint32_t hu32(int off){
    volatile uint8_t *p = base + off;
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static uint64_t hu64(int off){ return (uint64_t)hu32(off) | ((uint64_t)hu32(off+4) << 32); }

static void rd(uint32_t pos, uint8_t *dst, uint32_t n){
    pos %= cap;
    uint32_t first = cap - pos;
    if (first >= n) memcpy(dst, (const void*)(base+HDR+pos), n);
    else { memcpy(dst,(const void*)(base+HDR+pos),first); memcpy(dst+first,(const void*)(base+HDR),n-first); }
}
static uint32_t ru32(uint32_t pos){ uint8_t b[4]; rd(pos,b,4);
    return (uint32_t)b[0]|((uint32_t)b[1]<<8)|((uint32_t)b[2]<<16)|((uint32_t)b[3]<<24); }
static uint8_t ru8(uint32_t pos){ return base[HDR+(pos%cap)]; }

static void tail(uint32_t *pos, uint64_t *seq){
    uint64_t s = hu64(OFF_OLDSEQ); BARRIER(); uint32_t p = hu32(OFF_OLDPOS); *seq=s; *pos=p; }
static int alive(uint64_t seq){ BARRIER(); return hu64(OFF_OLDSEQ) <= seq; }

static int peek(uint32_t pos, uint64_t seq, uint32_t *olen, uint32_t *okey){
    uint8_t flag = ru8(pos);
    if (!alive(seq)) return R_OVER;
    if (flag==0) return R_EMPTY;
    uint32_t len = ru32(pos+1);
    if (!alive(seq)) return R_OVER;
    uint32_t flimit = hu32(OFF_FLIMIT);
    if (flag!=1 || len<INFO_SZ || len>INFO_SZ+flimit || len>cap-REC_OVERHEAD) return R_CORR;
    uint32_t key = ru32(pos+5);
    uint32_t trail = ru32(pos+5+len);
    if (!alive(seq)) return R_OVER;
    if (trail!=len) return R_CORR;
    *olen=len; *okey=key; return R_OK_;
}

static void msleep(int ms){ struct timespec t={ms/1000,(long)(ms%1000)*1000000L}; nanosleep(&t,0); }

static int shm_open_seg(void){
    key_t k = ftok("/", proj);
    if (k==(key_t)-1) return -1;
    int id = shmget(k, 0, 0);
    if (id<0) return -1;
    void *p = shmat(id, NULL, SHM_RDONLY);
    if (p==(void*)-1) return -1;
    base=(volatile uint8_t*)p; shmid=id; cap=hu32(OFF_CAP);
    if ((int)base[OFF_PROJ]!=proj || hu32(OFF_USER)!=4 || (cap!=0x80000 && cap!=0x8000)){
        shmdt((void*)base); base=NULL; return -1;
    }
    return 0;
}

static int sync_iframe(uint32_t *rpos, uint64_t *rseq){
    for(;;){
        uint32_t p; uint64_t s; tail(&p,&s);
        uint32_t bp=0; uint64_t bs=0; int found=0;
        for(;;){
            uint32_t len,key; int r=peek(p,s,&len,&key);
            if (r==R_OVER||r==R_CORR){ found=-1; break; }
            if (r==R_EMPTY) break;
            if (key==1){ bp=p; bs=s; found=1; }
            p=(p+len+REC_OVERHEAD)%cap; s++;
        }
        if (found<0) continue;
        if (!found){ msleep(20); continue; }
        *rpos=bp; *rseq=bs; return 0;
    }
}

/* ---- per-connection frame cursor ---- */
struct cur { uint32_t pos; uint64_t seq, last; int have; };

/* get the next committed AU into buf (<=MAXFRAME). returns len, 0 if none yet, -1 resync-happened */
static int next_au(struct cur *c, uint8_t *buf, int *is_key, uint64_t *ts_ms){
    uint32_t len,key;
    int r = peek(c->pos, c->seq, &len, &key);
    if (r==R_EMPTY) return 0;
    if (r==R_OVER || r==R_CORR){ sync_iframe(&c->pos,&c->seq); return -1; }
    uint32_t flen = len - INFO_SZ;
    if (flen > MAXFRAME){ c->pos=(c->pos+len+REC_OVERHEAD)%cap; c->seq++; return -1; }
    uint64_t ts = (uint64_t)ru32(c->pos+5+8) | ((uint64_t)ru32(c->pos+5+12)<<32);
    rd(c->pos+1+4+INFO_SZ, buf, flen);
    if (!alive(c->seq)){ sync_iframe(&c->pos,&c->seq); return -1; }
    int out = 0;
    if (!(c->have && c->seq <= c->last)){ out = (int)flen; c->last=c->seq; c->have=1; *is_key=(key==1); *ts_ms=ts; }
    c->pos=(c->pos+len+REC_OVERHEAD)%cap; c->seq++;
    return out;   /* 0 means skipped (dup); caller loops again */
}

/* ---- NAL splitting (Annex-B) ---- */
struct nal { const uint8_t *p; uint32_t n; };
static int split_nals(const uint8_t *b, uint32_t n, struct nal *out, int maxn){
    int cnt=0; uint32_t i=0;
    /* find first start code */
    while (i+3<n && !(b[i]==0&&b[i+1]==0&&(b[i+2]==1||(b[i+2]==0&&i+3<n&&b[i+3]==1)))) i++;
    while (i+3<n && cnt<maxn){
        uint32_t sc = (b[i+2]==1)?3:4;
        uint32_t start = i+sc;
        uint32_t j=start;
        while (j+3<=n){
            if (b[j]==0&&b[j+1]==0&&b[j+2]==1){ break; }
            if (j+4<=n && b[j]==0&&b[j+1]==0&&b[j+2]==0&&b[j+3]==1){ break; }
            j++;
        }
        if (j+3>n) j=n;
        out[cnt].p=b+start; out[cnt].n=(j>start)?(j-start):0;
        if (out[cnt].n>0) cnt++;
        i=j;
    }
    return cnt;
}

/* ---- base64 (for SDP sprop) ---- */
static const char B64[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int b64(const uint8_t *in, int n, char *out){
    int o=0,i=0;
    while (i<n){
        uint32_t v=in[i]<<16; int pad=2;
        if (i+1<n){ v|=in[i+1]<<8; pad=1; }
        if (i+2<n){ v|=in[i+2]; pad=0; }
        out[o++]=B64[(v>>18)&63]; out[o++]=B64[(v>>12)&63];
        out[o++]= pad>=2?'=':B64[(v>>6)&63];
        out[o++]= pad>=1?'=':B64[v&63];
        i+=3;
    }
    out[o]=0; return o;
}

static int writen(int fd, const uint8_t *b, size_t n){
    size_t off=0;
    while (off<n){ ssize_t w=send(fd,b+off,n-off,0);
        if (w<=0){ if (w<0&&errno==EINTR) continue; return -1; } off+=(size_t)w; }
    return 0;
}

/* capture SPS/PPS + first-byte profile from the newest keyframe */
static uint8_t g_sps[256], g_pps[64]; static int g_sps_n, g_pps_n;
static void capture_params(void){
    static uint8_t au[MAXFRAME];
    uint32_t pos; uint64_t seq; sync_iframe(&pos,&seq);
    uint32_t len,key; if (peek(pos,seq,&len,&key)!=R_OK_) return;
    uint32_t flen=len-INFO_SZ; if (flen>MAXFRAME) return;
    rd(pos+1+4+INFO_SZ, au, flen);
    struct nal ns[16]; int c=split_nals(au,flen,ns,16);
    for (int i=0;i<c;i++){ int t=ns[i].p[0]&0x1f;
        if (t==7 && ns[i].n<=sizeof g_sps){ memcpy(g_sps,ns[i].p,ns[i].n); g_sps_n=ns[i].n; }
        if (t==8 && ns[i].n<=sizeof g_pps){ memcpy(g_pps,ns[i].p,ns[i].n); g_pps_n=ns[i].n; }
    }
}

/* ---- RTP send (interleaved on RTSP TCP, channel 0) ---- */
static uint16_t g_seq_lo;
static int send_rtp(int fd, const uint8_t *pl, int n, int marker, uint32_t ts){
    uint8_t pkt[4+12+MAX_PAYLOAD+2];
    int rtp = 12 + n;
    pkt[0]=0x24; pkt[1]=0; pkt[2]=(rtp>>8)&0xff; pkt[3]=rtp&0xff;
    uint8_t *r=pkt+4;
    r[0]=0x80; r[1]=(uint8_t)((marker?0x80:0)|RTP_PT);
    r[2]=g_seq_lo>>8; r[3]=g_seq_lo&0xff; g_seq_lo++;
    r[4]=ts>>24; r[5]=ts>>16; r[6]=ts>>8; r[7]=ts;
    r[8]=0x13; r[9]=0x57; r[10]=0x9b; r[11]=0xdf;
    memcpy(r+12, pl, n);
    return writen(fd, pkt, 4+rtp);
}
static int send_nal(int fd, const uint8_t *nal, uint32_t n, int marker, uint32_t ts){
    if (n==0) return 0;
    if (n <= MAX_PAYLOAD) return send_rtp(fd, nal, n, marker, ts);
    /* FU-A */
    uint8_t ind = (nal[0]&0xE0)|28, typ = nal[0]&0x1f;
    uint32_t off=1; int first=1;
    uint8_t frag[MAX_PAYLOAD];
    while (off<n){
        uint32_t chunk = n-off; if (chunk>MAX_PAYLOAD-2) chunk=MAX_PAYLOAD-2;
        int last = (off+chunk>=n);
        frag[0]=ind;
        frag[1]=(uint8_t)((first?0x80:0)|(last?0x40:0)|typ);
        memcpy(frag+2, nal+off, chunk);
        if (send_rtp(fd, frag, chunk+2, (last&&marker)?1:0, ts)<0) return -1;
        off+=chunk; first=0;
    }
    return 0;
}

static int read_request(int fd, char *buf, int cap_){
    int n=0;
    while (n<cap_-1){
        char c; ssize_t r=recv(fd,&c,1,0);
        if (r<=0){ if (r<0&&errno==EINTR) continue; return -1; }
        buf[n++]=c;
        if (n>=4 && buf[n-4]=='\r'&&buf[n-3]=='\n'&&buf[n-2]=='\r'&&buf[n-1]=='\n') break;
    }
    buf[n]=0; return n;
}
static int get_cseq(const char *req){
    const char *p=strstr(req,"CSeq:"); if(!p) p=strstr(req,"Cseq:");
    return p? atoi(p+5):0;
}

static void serve_rtsp(int fd){
    char req[2048], resp[1024];
    int played=0;
    /* RTSP handshake */
    while (!played){
        int n=read_request(fd,req,sizeof req);
        if (n<=0) return;
        int cseq=get_cseq(req);
        if (!strncmp(req,"OPTIONS",7)){
            snprintf(resp,sizeof resp,
                "RTSP/1.0 200 OK\r\nCSeq: %d\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n",cseq);
            if (writen(fd,(uint8_t*)resp,strlen(resp))<0) return;
        } else if (!strncmp(req,"DESCRIBE",8)){
            capture_params();
            char sp[400], pp[120]; sp[0]=pp[0]=0;
            if (g_sps_n>0) b64(g_sps,g_sps_n,sp);
            if (g_pps_n>0) b64(g_pps,g_pps_n,pp);
            unsigned pli = g_sps_n>=4 ? ((g_sps[1]<<16)|(g_sps[2]<<8)|g_sps[3]) : 0x4d0032;
            char sdp[900];
            int sl=snprintf(sdp,sizeof sdp,
                "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=vidcat\r\nt=0 0\r\n"
                "m=video 0 RTP/AVP 96\r\nc=IN IP4 0.0.0.0\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1;profile-level-id=%06x;sprop-parameter-sets=%s,%s\r\n"
                "a=control:trackID=0\r\n", pli, sp, pp);
            snprintf(resp,sizeof resp,
                "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Type: application/sdp\r\nContent-Length: %d\r\n\r\n",
                cseq, sl);
            if (writen(fd,(uint8_t*)resp,strlen(resp))<0) return;
            if (writen(fd,(uint8_t*)sdp,sl)<0) return;
        } else if (!strncmp(req,"SETUP",5)){
            snprintf(resp,sizeof resp,
                "RTSP/1.0 200 OK\r\nCSeq: %d\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n"
                "Session: 42424242\r\n\r\n",cseq);
            if (writen(fd,(uint8_t*)resp,strlen(resp))<0) return;
        } else if (!strncmp(req,"PLAY",4)){
            snprintf(resp,sizeof resp,
                "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 42424242\r\nRTP-Info: url=trackID=0;seq=0\r\n\r\n",cseq);
            if (writen(fd,(uint8_t*)resp,strlen(resp))<0) return;
            played=1;
        } else if (!strncmp(req,"TEARDOWN",8)){
            snprintf(resp,sizeof resp,"RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n",cseq);
            writen(fd,(uint8_t*)resp,strlen(resp)); return;
        } else {
            snprintf(resp,sizeof resp,"RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n",cseq);
            if (writen(fd,(uint8_t*)resp,strlen(resp))<0) return;
        }
    }
    /* PLAY: stream RTP, drain any incoming (TEARDOWN / RTCP) */
    static uint8_t au[MAXFRAME];
    struct cur c; memset(&c,0,sizeof c);
    sync_iframe(&c.pos,&c.seq);
    int idle=0;
    for(;;){
        /* non-blocking check for client messages */
        fd_set rs; FD_ZERO(&rs); FD_SET(fd,&rs);
        struct timeval tv={0,0};
        if (select(fd+1,&rs,0,0,&tv)>0 && FD_ISSET(fd,&rs)){
            char tmp[512]; ssize_t r=recv(fd,tmp,sizeof tmp,0);
            if (r<=0) return;
            if (memmem(tmp,r,"TEARDOWN",8)) return;
        }
        int is_key=0; uint64_t ts_ms=0;
        int len = next_au(&c, au, &is_key, &ts_ms);
        if (len==0){ if(++idle>300){ /* re-check segment on long idle */ } msleep(8); continue; }
        if (len<0){ continue; }   /* resync / dup */
        idle=0;
        uint32_t ts=(uint32_t)(ts_ms*90u);
        struct nal ns[24]; int nc=split_nals(au,(uint32_t)len,ns,24);
        for (int i=0;i<nc;i++){
            int marker=(i==nc-1);
            if (send_nal(fd, ns[i].p, ns[i].n, marker, ts)<0) return;
        }
    }
}

int main(int argc, char **argv){
    if (argc<3){ fprintf(stderr,"usage: %s <num 0|1> <port>\n",argv[0]); return 2; }
    g_num=atoi(argv[1]); proj=g_num+1; int port=atoi(argv[2]);
    signal(SIGPIPE,SIG_IGN);
    while (shm_open_seg()<0){ fprintf(stderr,"vidcat: waiting for shm (num %d)\n",g_num); msleep(1000); }
    fprintf(stderr,"vidcat: num %d proj %d cap 0x%x shmid %d, RTSP on %d\n",g_num,proj,cap,shmid,port);
    int ls=socket(AF_INET,SOCK_STREAM,0); int one=1;
    setsockopt(ls,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
    struct sockaddr_in sa; memset(&sa,0,sizeof sa);
    sa.sin_family=AF_INET; sa.sin_addr.s_addr=htonl(INADDR_ANY); sa.sin_port=htons((uint16_t)port);
    if (bind(ls,(struct sockaddr*)&sa,sizeof sa)<0){ perror("bind"); return 1; }
    if (listen(ls,2)<0){ perror("listen"); return 1; }
    for(;;){
        struct sockaddr_in ca; socklen_t cl=sizeof ca;
        int fd=accept(ls,(struct sockaddr*)&ca,&cl);
        if (fd<0){ if (errno==EINTR) continue; msleep(200); continue; }
        int one2=1; setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one2,sizeof one2);
        fprintf(stderr,"vidcat: client %s\n",inet_ntoa(ca.sin_addr));
        serve_rtsp(fd);
        close(fd);
        fprintf(stderr,"vidcat: client gone\n");
    }
    return 0;
}
