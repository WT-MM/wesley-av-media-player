"""Bounded mixed-stream specimens and unqualified audio-mode controls."""
import argparse,pathlib,subprocess
p=argparse.ArgumentParser();p.add_argument('--root',required=True);p.add_argument('--ffmpeg',required=True);a=p.parse_args();root=pathlib.Path(a.root);root.mkdir(parents=True,exist_ok=True)
base=[a.ffmpeg,'-v','error','-y','-f','lavfi','-i','testsrc2=size=160x96:rate=25:duration=2','-f','lavfi','-i','sine=frequency=513:sample_rate=48000:duration=2']
for name,options in [('mixed-fragmented.mp4',['-c:v','libx264','-bf','0','-c:a','aac','-movflags','empty_moov+frag_keyframe']),('mixed.flv',['-c:v','libx264','-bf','0','-c:a','aac']),('positive-aac.flv',['-c:v','libx264','-bf','0','-c:a','aac','-af','asetpts=PTS+4096']),('mixed-opus.mkv',['-c:v','libx265','-x265-params','log-level=error:pools=1:frame-threads=1:bframes=0','-c:a','libopus','-application','lowdelay','-b:a','64k','-vbr','off']),('mixed-hybrid.mkv',['-c:v','libx265','-x265-params','log-level=error:pools=1:frame-threads=1:bframes=0','-c:a','libopus','-b:a','32k','-vbr','off'])]:
 command=base+options
 if name in ['mixed-fragmented.mp4','mixed.flv']:
  command=[x.replace('rate=25:duration=2','rate=25:duration=1.92') for x in command]
  command+=['-af','atrim=end_sample=91136,asetpts=PTS+1024']
  if name.endswith('.mp4'):command+=['-video_track_timescale','48000']
 subprocess.run(command+[str(root/name)],check=True)
# As FFmpeg and streaming tools write an FLV: B-frames delay the picture, and the
# sound with it. Then a stream that was already running when it was recorded.
late=[x.replace('48000','44100') for x in base]+['-c:v','libx264','-bf','2','-c:a','aac']
subprocess.run(late+[str(root/'late.flv')],check=True)
subprocess.run(late+['-an',str(root/'late-picture-only.flv')],check=True)
subprocess.run(late+['-output_ts_offset','2',str(root/'already-running.flv')],check=True)
# Video of a real rate beside a small audio track.
subprocess.run([a.ffmpeg,'-v','error','-y','-f','lavfi','-i','testsrc2=size=640x360:rate=25:duration=6,noise=alls=40:allf=t','-f','lavfi','-i','sine=frequency=513:sample_rate=48000:duration=6',
 '-c:v','libx264','-bf','0','-preset','ultrafast','-g','25','-b:v','10M','-c:a','aac','-movflags','empty_moov+frag_keyframe',str(root/'dense-fragmented.mp4')],check=True)
subprocess.run([a.ffmpeg,'-v','error','-y','-i',str(root/'dense-fragmented.mp4'),'-c','copy',str(root/'dense.flv')],check=True)
subprocess.run([a.ffmpeg,'-v','error','-y','-stream_loop','1','-i',str(root/'dense-fragmented.mp4'),'-c:v','copy','-c:a','aac','-flvflags','add_keyframe_index',str(root/'dense-listed.flv')],check=True)
# hev1 (in-band parameter sets; AVFoundation calls the track unplayable) with
# 10-bit video, 5.1 AAC and MP4 chapters; the same chapters in Matroska.
chapters=root/'chapters.ffmetadata'
chapters.write_text(';FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1500\ntitle=a\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=1500\nEND=3000\ntitle=b\n')
chaptered=[a.ffmpeg,'-v','error','-y','-f','lavfi','-i','testsrc2=size=160x96:rate=25:duration=3','-f','lavfi','-i','aevalsrc=0.2*sin(2*PI*440*t)|0.1*sin(2*PI*550*t)|0|0|0|0:s=48000:c=5.1:d=3','-i',str(chapters),'-map','0:v','-map_chapters','2']
subprocess.run(chaptered+['-map','1:a','-c:v','libx265','-tag:v','hev1','-pix_fmt','yuv420p10le','-x265-params','log-level=error:pools=1:frame-threads=1','-c:a','aac','-fflags','+bitexact',str(root/'hev1-chapters.mp4')],check=True)
subprocess.run(chaptered+['-c:v','libx264','-bf','0',str(root/'chapters.mkv')],check=True)
