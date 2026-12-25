// sound_align REFERENCE RECORDING: both raw s16 stereo 48 kHz. Every 2 s of the recording, where in the reference it is (normalised
// cross-correlation of half a second at 6 kHz). "rec-ref" stays constant if the sound keeps the pace of the reference.
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
static float *load(const char *f,int *n){FILE *h=fopen(f,"rb");fseek(h,0,2);long b=ftell(h);rewind(h);short *a=malloc(b);fread(a,1,b,h);fclose(h);int m=b/4/8;float *o=malloc(m*4);for(int i=0;i<m;i++){float s=0;for(int k=0;k<8;k++)s+=a[(i*8+k)*2]+a[(i*8+k)*2+1];o[i]=s/16;}free(a);*n=m;return o;}
int main(int c,char **v){int nr,nx;float *r=load(v[1],&nr),*x=load(v[2],&nx);int W=3000;double prev=0;
 for(int t=0;t+W<nx;t+=12000){double ex=0;for(int i=0;i<W;i++)ex+=x[t+i]*x[t+i];if(ex/W<400){printf("%6.1f silent\n",t/6000.0);continue;}
  double best=-1;int at=0;double er=0;for(int i=0;i<W;i++)er+=r[i]*r[i];
  for(int s=0;s+W<nr;s++){float d=0;for(int i=0;i<W;i++)d+=x[t+i]*r[s+i];double q=d/sqrt(ex*er+1);if(q>best){best=q;at=s;}er+=r[s+W]*r[s+W]-r[s]*r[s];}
  printf("%6.1f ref %8.3f corr %.3f  rec-ref %8.3f\n",t/6000.0,at/6000.0,best,(t-at)/6000.0);}
}
