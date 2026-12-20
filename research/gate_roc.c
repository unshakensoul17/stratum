#include "hybmem_entropy.h"
#include "lzav.h"
#include "lz4.h"
#include <zstd.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

enum { PAGE=4096, THRESHOLDS=5, CODECS=3 };
struct confusion { size_t tn, fp, fn, tp; };
static _Alignas(64) unsigned char scratch[PAGE+1024], table[65536];
int main(int argc,char **argv) {
    if(argc!=2) return 1;
    FILE *f=fopen(argv[1],"rb");
    if(!f) return 1;
    ZSTD_CCtx *ctx=ZSTD_createCCtx();
    if(!ctx) return 1;
    ZSTD_CCtx_setParameter(ctx,ZSTD_c_compressionLevel,-2);
    ZSTD_CCtx_setParameter(ctx,ZSTD_c_contentSizeFlag,0);
    ZSTD_CCtx_setParameter(ctx,ZSTD_c_windowLog,12);
    const unsigned thresholds[THRESHOLDS]={120,140,150,160,170};
    const char *names[CODECS]={"lz4","lzav","zstd-2"};
    struct confusion stats[CODECS][THRESHOLDS][2]={0};
    unsigned char page[PAGE];
    size_t bytes,n=0;
    while((bytes=fread(page,1,PAGE,f))) {
        for(size_t i=bytes;i<PAGE;i++) page[i]=0;
        unsigned d=hybmem_sample_distinct(page,256);
        int lz4=LZ4_compress_default((const char *)page,(char *)scratch,PAGE,PAGE-1);
        int lzav=lzav_compress(page,scratch,PAGE,sizeof scratch,table,sizeof table,6);
        size_t zstd=ZSTD_compress2(ctx,scratch,sizeof scratch,page,PAGE);
        size_t lens[CODECS]={lz4>0?(size_t)lz4:PAGE,lzav>0?(size_t)lzav:PAGE,
                             ZSTD_isError(zstd)?PAGE:zstd};
        n++;
        for(unsigned c=0;c<CODECS;c++)
            for(unsigned t=0;t<THRESHOLDS;t++)
                for(unsigned margin=0;margin<2;margin++) {
                    int truth=margin ? lens[c]>3584 : lens[c]>=PAGE;
                    struct confusion *s=&stats[c][t][margin];
                    if(d>=thresholds[t]) { if(truth) s->tp++; else s->fp++; }
                    else { if(truth) s->fn++; else s->tn++; }
                }
    }
    for(unsigned c=0;c<CODECS;c++)
        for(unsigned t=0;t<THRESHOLDS;t++)
            for(unsigned margin=0;margin<2;margin++) {
                struct confusion s=stats[c][t][margin];
                printf("%s,%u,%u,%zu,%zu,%zu,%zu,%zu\n",names[c],thresholds[t],
                    margin?512:1,n,s.tp,s.fp,s.tn,s.fn);
            }
    int err=ferror(f);
    fclose(f);
    ZSTD_freeCCtx(ctx);
    return err?1:0;
}
