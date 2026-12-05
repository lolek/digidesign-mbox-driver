#define main mboxd_main
#include "../src/engine/mboxd.c"
#undef main
/* Full-duplex simulation. Device crystal at (1+ppm) relative to the Mac clock.
   Core Audio uses IO buffer `bs`, with random scheduling jitter. */
static unsigned rng=12345; static double urand(void){ rng=rng*1103515245u+12345u; return ((rng>>8)&0xffff)/65536.0; }
static double capm=0, idle_from=-1, idle_to=-1; static int run(double ppm, int bs, double secs, double fo, double fi, const char*dumpo, const char*dumpi){
  shm_unlink(MB_RING_NAME); int cr; g_ring=mb_ring_create(&cr);
  /* reset engine state like run_session */
  g_fb_rd=g_fb_wr=0; g_play_init=g_priming=0; g_play_head=g_last_wmax=0; g_reanchors=0;
  memset(&g_in_ctl,0,sizeof g_in_ctl); memset(&g_out_ctl,0,sizeof g_out_ctl); memset(&g_in_rs,0,sizeof g_in_rs);
  g_in_corr=g_out_corr=0; g_play_pos=0; g_in_last_rd=0; g_in_rd_change_us=0;
  g_rate_frames=g_rate_pkts=0; g_rate_tick=0; g_rate_have=0; g_dev_ratio=1.0; g_chunk=512.0; g_idle_tx=0; g_win_n=0; g_win_min=1e18; g_prime_writes=0; g_in_chunk=2048.0; g_in_active_since=0; g_hw_frames=0;
  struct libusb_transfer *t=libusb_alloc_transfer(PKTS_PER_XFER); uint8_t *b=calloc(PKTS_PER_XFER,MAX_PKT_BYTES);
  libusb_fill_iso_transfer(t,NULL,EP_OUT,b,PKTS_PER_XFER*MAX_PKT_BYTES,PKTS_PER_XFER,NULL,NULL,0);
  FILE*fo_=dumpo?fopen(dumpo,"wb"):NULL; FILE*fi_=dumpi?fopen(dumpi,"wb"):NULL;
  double acc=0; long kdev=0; uint64_t st=0; double ca_next_io=0; long io_k=0; uint64_t rdpos=0;
  float io[2048*2]; uint8_t pkt[MAX_PKT_BYTES];
  long ms=(long)(secs*1000), under=0, drops=0; double prev_o=0, prev_i=0, maxso=0, maxsi=0; long bado=0, badi=0; int so=0, si=0;
  double limo=0.5*2*M_PI*fo/48000*1.03, limi=0.5*2*M_PI*fi/48000*1.03;
  for(long m=0;m<ms;m++){
    /* device: one USB frame (1 ms) of capture */
    acc+=48.0*(1.0+ppm*1e-6); int fr=(int)acc; acc-=fr;
    for(int i=0;i<fr;i++){ int32_t v=(int32_t)lrint(0.5*sin(2*M_PI*fi*(double)kdev/(48000.0*(1.0+ppm*1e-6)))*8388607.0); kdev++;
      for(int c=0;c<2;c++){ pkt[(i*2+c)*3]=(v>>16)&0xff; pkt[(i*2+c)*3+1]=(v>>8)&0xff; pkt[(i*2+c)*3+2]=v&0xff; } }
    rate_account(fr,1); handle_in(pkt, fr*6);
    /* Core Audio IO cycles on the Mac clock (ms*48 frames), jittered */
    double ca_now=m*48.0*(1.0+capm*1e-6);
    while(ca_now >= ca_next_io){
      /* output: write bs frames at sample time st (st runs ahead of now by bs+safety) */
      int idle_now = idle_from>=0 && m>=idle_from*1000 && m<idle_to*1000;
      if(idle_now){ st=(uint64_t)(ca_now+2*bs+256); }   /* Core Audio stopped: no writes, timeline moves on */
      while(!idle_now && (double)st < ca_now + 2*bs + 256){
        for(int i=0;i<bs;i++){ float v=(float)(0.5*sin(2*M_PI*fo*(double)(st+i)/48000.0)); io[i*2]=io[i*2+1]=v; }
        mb_out_write_at(g_ring, st, io, bs); st+=bs; }
      /* input: read bs frames */
      if(m>3000){
        uint64_t w=mb_load(&g_ring->inWrite), rd=mb_load(&g_ring->inRead); uint32_t av=(uint32_t)(w-rd);
        int warm=m>20000; if(warm && av>(uint32_t)bs+MB_TARGET_FILL) drops++;
        uint32_t got=mb_in_read(g_ring,io,bs); if(warm&&got<(uint32_t)bs) under++;
        for(uint32_t i=0;i<got;i++){ double y=io[i*2]; if(warm&&si){double d=fabs(y-prev_i); if(d>maxsi)maxsi=d; if(d>limi)badi++;} prev_i=y; si=1; if(fi_&&warm) fwrite(&io[i*2],4,1,fi_); }
      }
      io_k++; ca_next_io = io_k*(double)bs + bs*0.3*(urand()-0.5);  /* fixed timeline, +-15 % jitter */
    }
    /* every 8 ms the engine prepares an OUT transfer */
    if(idle_from>=0 && m==(long)(idle_to*1000)-1) printf("  end of idle: out corr %+.1f ppm\n", g_out_corr*1e6);
    if(m%8==7){ prepare_out(t);
      for(int i=0;i<PKTS_PER_XFER;i++){ uint8_t*p=libusb_get_iso_packet_buffer(t,i); int k=t->iso_packet_desc[i].length/6;
        for(int j=0;j<k;j++){ int32_t v=(p[j*6]<<16)|(p[j*6+1]<<8)|p[j*6+2]; if(v&0x800000)v|=~0xffffff; double y=v/8388607.0;
          int warm=m>20000 && !(idle_from>=0 && m>=idle_from*1000-200 && m<idle_to*1000+500);  /* idle edges: sound stops/starts by design */
          if(warm&&so){double d=fabs(y-prev_o); if(d>maxso)maxso=d; if(d>limo)bado++;} prev_o=y; so=1; if(fo_&&warm){float yf=(float)y; fwrite(&yf,4,1,fo_);} } } }
  }
  if(fo_)fclose(fo_); if(fi_)fclose(fi_);
  printf("ppm %+6.0f bs %4d %5.0fs | OUT reanchors %llu badsteps %ld maxstep %.4f/%.4f corr %+.1fppm | IN under %ld drops %ld badsteps %ld | dev_ratio %+.2fppm\n",
    ppm,bs,secs,(unsigned long long)g_reanchors,bado,maxso,limo,g_out_corr*1e6,under,drops,badi,(g_dev_ratio-1)*1e6);
  return (g_reanchors||bado||under||drops||badi)?1:0;
}
int main(int argc,char**argv){ sinc_init(); int bad=0; if(getenv("CAPPM")) capm=atof(getenv("CAPPM"));
  if(getenv("IDLE")){ idle_from=30; idle_to=30+atof(getenv("IDLE")); }
  if(argc>1){ return run(atof(argv[1]),atoi(argv[2]),atof(argv[3]),atof(argv[4]),atof(argv[4]),argv[5],argv[6]); }
  double p[]={0,30,-30,100,-100,500,-500}; int bss[]={128,512,1024,2048};
  for(int i=0;i<7;i++) for(int j=0;j<4;j++) bad+=run(p[i],bss[j],60,997,997,NULL,NULL);
  shm_unlink(MB_RING_NAME); printf(bad?"FAIL\n":"ALL OK\n"); return bad; }
