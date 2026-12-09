/* Offline private-file harness for runtime/cri/adx.c; no game process access. */
#include "adx.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
int main(int argc,char **argv) {
    FILE *file;
    long length;
    uint8_t *bytes;
    int16_t *pcm;
    struct mgr_adx_state state;
    size_t frames=0,capacity;
    int status;
    if (argc!=2) { fprintf(stderr,"Usage: cri_adx_decode bounded-prefix.adx > private.pcm\n");return 2; }
    file=fopen(argv[1],"rb");if (!file) return 3;
    if (fseek(file,0,SEEK_END) || (length=ftell(file))<0 || length>1024*1024 || fseek(file,0,SEEK_SET)) {fclose(file);return 4;}
    bytes=(uint8_t *)malloc((size_t)length+1);if (!bytes) {fclose(file);return 5;}
    if (fread(bytes,1,(size_t)length,file)!=(size_t)length) {free(bytes);fclose(file);return 6;}
    fclose(file);
    status=mgr_adx_open(&state,bytes,(size_t)length);
    if (status) {fprintf(stderr,"ADX open status=%d\n",status);free(bytes);return 7;}
    capacity=MGR_ADX_MAX_GROUPS*32*state.channels;
    pcm=(int16_t *)malloc(capacity*sizeof(*pcm));if (!pcm) {free(bytes);return 8;}
    status=mgr_adx_decode(&state,bytes+state.header_size,(size_t)length-state.header_size,pcm,capacity,&frames);
    if (!status && fwrite(pcm,sizeof(*pcm),frames*state.channels,stdout)!=frames*state.channels) status=-99;
    if (status) fprintf(stderr,"ADX decode status=%d\n",status);
    free(pcm);free(bytes);
    return status?9:0;
}
