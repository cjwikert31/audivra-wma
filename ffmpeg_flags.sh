# The ONLY parts of FFmpeg we build: file readers and decoders for the formats Android
# can't play by itself. Everything else is switched off, which keeps the library small
# and the license LGPL (no GPL or non-free parts).
#   WMA:        asf reader + WMA 1/2/Pro/Lossless/Voice
#   Monkey's Audio (.ape), WavPack (.wv), Musepack (.mpc), True Audio (.tta), TAK (.tak)
#   DSD:        .dsf and .dff (including DST-compressed .dff)
#   AIFF/AIFC:  .aif / .aiff
#   FLAC:       only used to cut tracks out of one-file CUE albums when casting
FFMPEG_FLAGS=(
  --disable-everything --disable-programs --disable-doc --disable-debug
  --disable-avdevice --disable-avfilter --disable-swscale --disable-network --disable-autodetect
  --disable-gpl --disable-nonfree --disable-version3
  --enable-small --enable-pic --disable-shared --enable-static
  --enable-protocol=file
  --enable-demuxer=asf,ape,wv,mpc,mpc8,tta,tak,dsf,iff,aiff,flac
  --enable-decoder=wmav1,wmav2,wmapro,wmalossless,wmavoice
  --enable-decoder=ape,wavpack,mpc7,mpc8,tta,tak,flac
  --enable-decoder=dsd_lsbf,dsd_msbf,dsd_lsbf_planar,dsd_msbf_planar,dst
  --enable-decoder=pcm_s8,pcm_u8,pcm_s16be,pcm_s24be,pcm_s32be,pcm_f32be,pcm_f64be,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le,pcm_alaw,pcm_mulaw
  --enable-parser=tak,flac
  --enable-swresample
)
