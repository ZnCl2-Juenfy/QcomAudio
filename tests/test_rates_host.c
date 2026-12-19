#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/qcom_rates.h"

static void tone(unsigned rate, unsigned hz, int reject) {
    int16_t in[960*2], history[96*2] = {0}, out[480*2];
    unsigned count=rate/100, crossings=0;
    double power=0;
    int last=0;
    for (unsigned block=0;block<101;block++) {
        for (unsigned i=0;i<count;i++) {
            double t=(double)(block*count+i)/rate;
            in[i*2]=(int16_t)round(16000*sin(6.283185307179586*hz*t));
            in[i*2+1]=-12345;
        }
        qaud_to_48k(out,in,history,rate);
        memcpy(history,in+(count-96)*2,sizeof(history));
        if (!block) continue;
        for (unsigned i=0;i<480;i++) {
            assert(out[i*2+1]==-12345);
            if (last<0 && out[i*2]>=0) crossings++;
            last=out[i*2];
            power+=(double)last*last;
        }
    }
    double rms=sqrt(power/48000.0);
    printf("%u -> 48000, %u Hz, RMS %.2f, crossings %u\n",rate,hz,rms,crossings);
    if(reject) assert(rms<5);
    else {
        assert(rms>11000 && rms<11600);
        assert(crossings>=hz-1 && crossings<=hz+1);
    }
}
int main(void) {
    unsigned rates[]={44100,48000,96000};
    for(unsigned i=0;i<3;i++) {
        unsigned rate=rates[i];
        QAUD_CLOCK c=qaud_clock(rate);
        assert(c.bclk==rate*32);
        assert(2*((qcomaud_10ms_bytes(rate)+63)&~63U)<=8192);
        QCOMAUD_SPK_EQ_BLOB eq;
        qcomaud_spk_eq_init_pixelos_default(&eq);
        assert(qaud_remap_eq(&eq,rate));
        assert(qcomaud_spk_eq_validate_blob(&eq));
    }
    tone(44100,997,0); tone(96000,997,0); tone(96000,30000,1);
    return 0;
}
