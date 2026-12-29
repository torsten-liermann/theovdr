// Validate the NetCeiver and active DVB-C tuner slots before startup.
// Protocol reference: libnetceiver f13dc512, recv_ccpp.c, tools.c, recv_tv.c.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <stdio.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <zlib.h>
#include <libxml/parser.h>
#define MAXNET 4
#define MAXBOX 8
#define MAXFE 32
#define PORT 23000
#define GROUP "ff18:1100::"
static unsigned char pkt[65536], plain[1024*1024];
struct frontend { char name[129], type[24], slot[18], pref[18], min[18], max[18]; };
struct device { char id[129], fw[81], hw[81], app[81], peer[INET6_ADDRSTRLEN]; int nf; struct frontend fe[MAXFE]; };
enum result { OK, EMPTY, GZIP, DTD, XML, PLATFORM, LIMIT, NUM };
struct net { unsigned rejects[NUM], legacy, compressed, accepted_legacy;
    size_t max_wire, max_xml;
    const char *name; unsigned index, count, packets, rejected; struct device box[MAXBOX]; };
static struct net net[MAXNET];
static int same(const xmlNode *n,const char *tag){
    return n && n->type==XML_ELEMENT_NODE && xmlStrEqual(n->name,BAD_CAST tag);
}
// No network-provided identifiers, control characters, or arbitrary XML in the report.
static void field(xmlNode *p,const char *tag,char *out,size_t cap){
    for(xmlNode *n=p->children;n;n=n->next)if(same(n,tag)){
        xmlChar *s=xmlNodeGetContent(n);
        if(!s)return;
        size_t k=0;
        for(xmlChar *q=s;*q&&k+1<cap;q++){
            if(!k&&*q<=32)continue;
            out[k++]=(*q>=32&&*q<=126)?*q:' ';
        }
        while(k&&out[k-1]==' ')k--;
        out[k]=0;xmlFree(s);return;
    }
}
#define GET(P,T,F) field(P,T,F,sizeof(F))
// Compatibility with the XML writer in Reel's diseqcsetting.c and C94.
// Never resolve a DTD. Only blank the exact known external declaration
// in the prologue. A second declaration or internal subset remains forbidden.
static int reel_prologue(unsigned char *data,size_t n){
    const char *const allowed[]={
        "<!DOCTYPE root SYSTEM \"tree2.dtd\">","<!DOCTYPE root SYSTEM 'tree2.dtd'>",
        "<!DOCTYPE rdf:RDF SYSTEM \"tree2.dtd\">","<!DOCTYPE rdf:RDF SYSTEM 'tree2.dtd'>"
    };
    unsigned char *pos=memmem(data,n,"<!DOCTYPE",9);
    if(!pos)return 0;
    unsigned char *q=data;
    if(n>=3&&!memcmp(data,"\xef\xbb\xbf",3))q+=3;
    if(pos>=q && (size_t)(pos-q)>=5 && !memcmp(q,"<?xml",5)){
        unsigned char *end=memmem(q,(size_t)(pos-q),"?>",2);
        if(!end)return -1;
        q=end+2;
    }
    while(q<pos&&(*q==' '||*q=='\r'||*q=='\n'||*q=='\t'))q++;
    if(q!=pos)return -1;
    size_t avail=n-(size_t)(pos-data);
    for(size_t i=0;i<sizeof(allowed)/sizeof(*allowed);i++){
        size_t k=strlen(allowed[i]);
        if(k<=avail&&!memcmp(pos,allowed[i],k)&&!memmem(pos+k,avail-k,"<!DOCTYPE",9)){
            memset(pos,' ',k);
            return 1;
        }
    }
    return -1;
}
static enum result unpack(unsigned char *data,size_t len,struct net *n,xmlDocPtr *out){
    if(len>n->max_wire)n->max_wire=len;
    if(len>=2&&data[0]==0x1f&&data[1]==0x8b){
        n->compressed++;
        z_stream zs={.next_in=data,.avail_in=(uInt)len,.next_out=plain,.avail_out=sizeof(plain)};
        if(inflateInit2(&zs,MAX_WBITS+16)!=Z_OK)return GZIP;
        int ret=inflate(&zs,Z_FINISH);
        len=zs.total_out;data=plain;
        inflateEnd(&zs);
        if(ret!=Z_STREAM_END)return GZIP;
    }
    while(len&&data[len-1]==0)len--;
    if(!len||memchr(data,0,len))return EMPTY;
    if(len>n->max_xml)n->max_xml=len;
    int legacy=reel_prologue(data,len);
    if(legacy<0)return DTD;
    n->legacy+=legacy;
    xmlDocPtr doc=xmlReadMemory((const char *)data,(int)len,NULL,"UTF-8",
       XML_PARSE_NONET|XML_PARSE_NOBLANKS|XML_PARSE_NOERROR|XML_PARSE_NOWARNING);
    if(!doc)return XML;
    if(doc->intSubset||doc->extSubset){xmlFreeDoc(doc);return DTD;}
    *out=doc;
    return OK;
}
static enum result parse(unsigned char *data,size_t len,struct device *d,struct net *n){
    xmlDocPtr doc=NULL;
    unsigned before=n->legacy;
    enum result result=unpack(data,len,n,&doc);
    if(result!=OK)return result;
    int legacy=n->legacy-before;
    xmlNode *root=xmlDocGetRootElement(doc);
    int platform=0,overflow=0;
    if(root&&!doc->intSubset&&!doc->extSubset)
    for(xmlNode *r=root->children;r;r=r->next)if(same(r,"Description"))
    for(xmlNode *c=r->children;c;c=c->next)if(same(c,"component"))
    for(xmlNode *p=c->children;p;p=p->next)if(same(p,"Description")){
        xmlChar *key=xmlGetProp(p,BAD_CAST "about");
        if(!key)continue;
        if(!xmlStrcmp(key,BAD_CAST "Platform")){
            platform++;
            GET(p,"UUID",d->id); GET(p,"FirmwareVersion",d->fw);
            GET(p,"HardwareVersion",d->hw); GET(p,"AppVersion",d->app);
        } else if(!xmlStrcmp(key,BAD_CAST "Tuner")){
            if(d->nf==MAXFE){overflow=1;xmlFree(key);continue;}
            struct frontend *f=&d->fe[d->nf++];
            GET(p,"Type",f->type);GET(p,"Name",f->name);GET(p,"Slot",f->slot);
            GET(p,"Preference",f->pref);GET(p,"FrequencyMin",f->min);GET(p,"FrequencyMax",f->max);
        }
        xmlFree(key);
    }
    xmlFreeDoc(doc);
    if(overflow)return LIMIT;
    if(platform!=1||!(d->id[0]||d->fw[0]||d->nf))return PLATFORM;
    n->accepted_legacy+=legacy;
    return OK;
}
static const char *val(const char *s){return s[0]?s:"?";}
static void summary(struct net *n){
    printf("%s: TCA-Pakete=%u verworfen=%u NetCeiver=%u\n",n->name,n->packets,n->rejected,n->count);
    if(n->packets){
        printf("  Gzip-Pakete=%u tree2.dtd erkannt=%u tree2.dtd akzeptiert=%u\n",
            n->compressed,n->legacy,n->accepted_legacy);
        printf("  Groesstes Paket=%zu Byte, nach Entpacken=%zu Byte\n",n->max_wire,n->max_xml);
        if(n->rejected)printf("  Fehler: Leer/NUL=%u Gzip=%u DTD=%u XML=%u Plattform=%u Limit=%u\n",
           n->rejects[EMPTY],n->rejects[GZIP],n->rejects[DTD],n->rejects[XML],n->rejects[PLATFORM],n->rejects[LIMIT]);
    }
    for(unsigned i=0;i<n->count;i++){
        struct device *d=&n->box[i];int cable=0;
        for(int j=0;j<d->nf;j++)cable+=!strcmp(d->fe[j].type,"DVB-C");
        printf("NetCeiver %u an %s: Tuner=%d davon DVB-C=%d\n",i+1,n->name,d->nf,cable);
        printf("  Firmware=%s Hardware=%s App=%s\n",val(d->fw),val(d->hw),val(d->app));
        printf("  Adresse=%s\n",val(d->peer));
        for(int j=0;j<d->nf;j++){
            struct frontend *f=&d->fe[j];
            printf("  Tuner %d: %s Slot=%s Preference=%s Name=%s\n",j+1,val(f->type),val(f->slot),val(f->pref),val(f->name));
            printf("    FrequencyMin=%s FrequencyMax=%s\n",val(f->min),val(f->max));
        }
    }
}
static int consume(struct net *n,size_t size,const struct in6_addr *source){
    n->packets++;
    struct device d={0};
    enum result reason=parse(pkt,size,&d,n);
    if(reason!=OK){n->rejects[reason]++;n->rejected++;return 0;}
    if(!d.id[0])inet_ntop(AF_INET6,source,d.id,sizeof(d.id));
    if(IN6_IS_ADDR_LINKLOCAL(source))inet_ntop(AF_INET6,source,d.peer,sizeof(d.peer));
    else strcpy(d.peer,"-");
    unsigned i=0;
    for(;i<n->count;i++)if(!strcmp(d.id,n->box[i].id))break;
    if(i==MAXBOX){n->rejects[LIMIT]++;n->rejected++;return 0;}
    if(i==n->count)n->count++;
    n->box[i]=d;
    return d.nf;
}
static long now(void){
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec;
}
#define CHECK(x) do {if((x)<0){perror(#x);return 2;}}while(0)
static int parse_slot(const char *s){
    if(!s[0]||(s[0]=='0'&&s[1])||strspn(s,"0123456789")!=strlen(s)||strlen(s)>2)return -1;
    long v=strtol(s,NULL,10);
    return v>=0&&v<=15?(int)v:-1;
}
static int parse_pref(const char *s,int *out){
    if(!strcmp(s,"-1")){*out=-1;return 1;}
    if(!s[0]||(s[0]=='0'&&s[1])||strspn(s,"0123456789")!=strlen(s)||strlen(s)>4)return 0;
    long v=strtol(s,NULL,10);
    if(v<0||v>1000)return 0;
    *out=(int)v;
    return 1;
}
// Accept 1..8 reported tuners in unique slots 0..15 with any name/firmware.
// Non-DVB-C tuners are allowed and excluded from the active DVB-C mask.
static unsigned expected(const struct device *d){
    if(d->nf<1||d->nf>8)return 0;
    unsigned seen=0,active=0;
    for(int i=0;i<d->nf;i++){
        const struct frontend *f=d->fe+i;
        int slot=parse_slot(f->slot),pref=0;
        if(slot<0||(seen&(1U<<slot))||!f->type[0]||!parse_pref(f->pref,&pref))return 0;
        seen|=1U<<slot;
        if(!strcmp(f->type,"DVB-C")&&pref>=0)active|=1U<<slot;
    }
    return active;
}

static int join4(int fd,unsigned index,const struct in6_addr *ip){
    struct ipv6_mreq grp={.ipv6mr_multiaddr=*ip,.ipv6mr_interface=index};
    return setsockopt(fd,IPPROTO_IPV6,IPV6_JOIN_GROUP,&grp,sizeof(grp));
}
static int number(xmlNode *p,const char *tag){
    char val[32]={0};
    GET(p,tag,val);
    if(!val[0]||strspn(val,"0123456789")!=strlen(val))return -1;
    long v=strtol(val,NULL,10);
    return v>=0&&v<=INT32_MAX?(int)v:-1;
}

struct counters {unsigned tra,rows,busy,idle,bad;};
static void status6(struct counters *stats,size_t len) {
    struct net tmp={0};xmlDocPtr doc=NULL;
    if(unpack(pkt,len,&tmp,&doc)!=OK){stats->bad++;return;}
    xmlNode *root=xmlDocGetRootElement(doc);
    if(root)
    for(xmlNode *r=root->children;r;r=r->next)if(same(r,"Description"))
    for(xmlNode *c=r->children;c;c=c->next)if(same(c,"component"))
    for(xmlNode *p=c->children;p;p=p->next)if(same(p,"Description")){
        xmlChar *key=xmlGetProp(p,BAD_CAST "about");
        if(!key)continue;
        int valid=xmlStrEqual(key,BAD_CAST "Tuner_Status");xmlFree(key);
        if(!valid)continue;
        int slot=number(p,"Slot"),used=number(p,"InUse");
        ++stats->rows;
        if(used>0)stats->busy++;
        if(used==0&&slot>=0&&slot<16)stats->idle|=1U<<slot;
    }
    xmlFreeDoc(doc);
}

int main(int argc,char **argv){
    setvbuf(stdout,NULL,_IOLBF,0);
    if(argc==2&&!strcmp(argv[1],"--stdin")){
        net[0].name="Labor";
        size_t s=fread(pkt,1,sizeof(pkt),stdin);
        consume(&net[0],s,&in6addr_loopback);summary(&net[0]);return net[0].count?0:1;
    }
    if(argc<3||argc>MAXNET+2)return 2;
    const int duration=atoi(argv[1]);
    if(duration<1||duration>180)return 2;
    int fd=socket(AF_INET6,SOCK_DGRAM|SOCK_CLOEXEC,0),one=1;CHECK(fd);
    CHECK(setsockopt(fd,IPPROTO_IPV6,IPV6_V6ONLY,&one,sizeof(one)));
    CHECK(setsockopt(fd,IPPROTO_IPV6,IPV6_RECVPKTINFO,&one,sizeof(one)));
    struct sockaddr_in6 addr={.sin6_family=AF_INET6,.sin6_port=htons(PORT)};
    CHECK(bind(fd,(struct sockaddr *)&addr,sizeof(addr)));
    struct ipv6_mreq grp={0};
    if(inet_pton(AF_INET6,GROUP,&grp.ipv6mr_multiaddr)!=1)return 2;
    int entries=argc-2,groups=0;
    for(int i=0;i<entries;i++){
        net[i].name=argv[i+2]; net[i].index=if_nametoindex(net[i].name);
        grp.ipv6mr_interface=net[i].index;
        if(net[i].index&&setsockopt(fd,IPPROTO_IPV6,IPV6_JOIN_GROUP,&grp,sizeof(grp))==0)groups++;
        else printf("%s: Multicast-Beitritt fehlgeschlagen: %s\n",net[i].name,strerror(errno));
    }
    if(!groups)return 2;
    struct counters stats={0};
    struct in6_addr tra;
    if(inet_pton(AF_INET6,"ff18:2100::",&tra)!=1)return 2;
    CHECK(join4(fd,net[0].index,&tra));
    long start=now(),first=0;
    struct pollfd poller={.fd=fd,.events=POLLIN};
    while(now()-start<duration){
        unsigned want=(entries==1&&net[0].count==1)?expected(net[0].box):0;
        if(first&&now()-first>=5&&want&&(stats.idle&want)==want&&stats.tra>=3)break;
        int ready=poll(&poller,1,400);
        if(ready<0&&errno==EINTR)continue;
        CHECK(ready); if(!ready)continue;
        struct sockaddr_in6 src={0};
        struct iovec vec={pkt,sizeof(pkt)};
        union {struct cmsghdr align;unsigned char buf[CMSG_SPACE(sizeof(struct in6_pktinfo))];} ctrl;
        struct msghdr msg={.msg_name=&src,.msg_namelen=sizeof(src),.msg_iov=&vec,.msg_iovlen=1,.msg_control=ctrl.buf,.msg_controllen=sizeof(ctrl.buf)};
        ssize_t size=recvmsg(fd,&msg,0);
        if(size<0&&errno==EINTR)continue;
        CHECK(size);
        if(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC))continue;
        for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)){
            if(c->cmsg_level!=IPPROTO_IPV6||c->cmsg_type!=IPV6_PKTINFO||c->cmsg_len<CMSG_LEN(sizeof(struct in6_pktinfo)))continue;
            struct in6_pktinfo info;memcpy(&info,CMSG_DATA(c),sizeof(info));
            if(info.ipi6_ifindex==net[0].index && IN6_ARE_ADDR_EQUAL(&info.ipi6_addr,&tra)){
                ++stats.tra;status6(&stats,(size_t)size);
                continue;
            }
            if(!IN6_ARE_ADDR_EQUAL(&info.ipi6_addr,&grp.ipv6mr_multiaddr))continue;
            for(int i=0;i<entries;i++)if(net[i].index==info.ipi6_ifindex&&consume(&net[i],size,&src.sin6_addr)&&!first)first=now();
        }
    }
    close(fd);
    int found=0;
    printf("Empfangsdauer %ld s, IPv6-Gruppe " GROUP ", UDP %d\n",now()-start,PORT);
    for(int i=0;i<entries;i++){summary(&net[i]);found+=net[i].count;}
    unsigned want=(found&&entries==1&&net[0].count==1)?expected(net[0].box):0;
    unsigned idle=want?(stats.idle&want):stats.idle;
    printf("Vorpruefung: Status=%u Zeilen=%u freie_Maske=%u belegt=%u XML_Fehler=%u\n",
           stats.tra,stats.rows,idle,stats.busy,stats.bad);
    if(!want)return 1;
    if(stats.busy||idle!=want||stats.tra<3||stats.bad)return 3;
    return 0;
}
