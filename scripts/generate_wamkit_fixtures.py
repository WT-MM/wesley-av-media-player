#!/usr/bin/env python3
"""Generate the small synthetic WAMKit proof assets using a local FFmpeg."""
import argparse,hashlib,json,os,pathlib,subprocess,shutil,tempfile
p=argparse.ArgumentParser();p.add_argument('--ffmpeg',required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args();a.output.mkdir(parents=True,exist_ok=True)
output=a.output; scratch=pathlib.Path(os.environ.get("TMPDIR", "/private/tmp/wam-wamkit-scratch"));scratch.mkdir(exist_ok=True)
workspace=tempfile.TemporaryDirectory(dir=scratch,prefix="fixtures-");a.output=pathlib.Path(workspace.name)
commands=[['-f','lavfi','-i','testsrc2=size=320x180:rate=25:duration=6','-f','lavfi','-i','sine=frequency=440:sample_rate=48000:duration=6','-c:v','libx264','-preset','ultrafast','-pix_fmt','yuv420p','-g','25','-bf','2','-c:a','aac','-b:a','96k',str(a.output/'av.mp4')],['-i',str(a.output/'av.mp4'),'-c:v','copy','-c:a','pcm_s16le',str(a.output/'av.mkv')],['-f','lavfi','-i','sine=frequency=440:sample_rate=48000:duration=2','-ac','2','-c:a','aac_at','-profile:a','4','-b:a','48k',str(a.output/'refused.m4a')]]
# Track fixtures: two audio tracks plus a tx3g track (MP4), and a text plus a
# PGS bitmap subtitle track beside two audio tracks (Matroska). Cues: "First
# cue" 1.0-2.5 s and "Second cue" 3.0-4.5 s; one 16x8 PGS object 1.0-2.5 s.
(a.output/'cues.srt').write_text('1\n00:00:01,000 --> 00:00:02,500\nFirst cue\n\n2\n00:00:03,000 --> 00:00:04,500\nSecond cue\n')
def segment(pts,kind,payload):return b'PG'+(pts*90).to_bytes(4,'big')+(0).to_bytes(4,'big')+bytes([kind])+len(payload).to_bytes(2,'big')+payload
def u16(v):return v.to_bytes(2,'big')
rle=b''.join(b'\x00'+bytes([0x80|16,1])+b'\x00\x00' for _ in range(8))
show=segment(1000,0x16,u16(320)+u16(180)+b'\x10'+u16(0)+b'\x80\x00\x00\x01'+u16(0)+b'\x00\x00'+u16(40)+u16(150))+segment(1000,0x17,b'\x01\x00'+u16(40)+u16(150)+u16(16)+u16(8))+segment(1000,0x14,b'\x00\x00'+bytes([1,235,128,128,255]))+segment(1000,0x15,u16(0)+b'\x00\xc0'+(len(rle)+4).to_bytes(3,'big')+u16(16)+u16(8)+rle)+segment(1000,0x80,b'')
clear=segment(2500,0x16,u16(320)+u16(180)+b'\x10'+u16(1)+b'\x00\x00\x00\x00')+segment(2500,0x80,b'')
(a.output/'cues.sup').write_bytes(show+clear)
commands+=[['-f','lavfi','-i','testsrc2=size=320x180:rate=25:duration=6','-f','lavfi','-i','sine=frequency=440:sample_rate=48000:duration=6','-f','lavfi','-i','sine=frequency=660:sample_rate=48000:duration=6','-i',str(a.output/'cues.srt'),'-map','0','-map','1','-map','2','-map','3','-c:v','libx264','-preset','ultrafast','-pix_fmt','yuv420p','-g','25','-bf','2','-c:a','aac','-b:a','96k','-c:s','mov_text','-metadata:s:a:0','language=eng','-metadata:s:a:0','title=English','-metadata:s:a:1','language=fre','-metadata:s:a:1','title=French','-metadata:s:s:0','language=eng','-disposition:a:1','0',str(a.output/'tracks.mp4')],
 ['-copyts','-i',str(a.output/'tracks.mp4'),'-i',str(a.output/'cues.srt'),'-f','sup','-i',str(a.output/'cues.sup'),'-map','0:v','-map','0:a:0','-map','0:a:1','-map','1','-map','2','-c:v','copy','-c:a','pcm_s16le','-c:s:0','srt','-c:s:1','copy','-metadata:s:a:0','language=eng','-metadata:s:a:0','title=English','-metadata:s:a:1','language=fre','-metadata:s:a:1','title=French','-metadata:s:s:0','language=eng','-metadata:s:s:1','language=eng','-metadata:s:s:1','title=Signs',str(a.output/'tracks.mkv')]]
# VobSub: one hand-built 16x8 SPU shown at 1.0 s for 132*1024/90000 s, in an
# MPEG-PS .sub with its .idx (palette, size), muxed to Matroska as S_VOBSUB.
line=b'\x04\x10'  # 12-bit run code: 16 pixels of colour 1, byte aligned
def u12pair(a,b):return bytes([a>>4,((a&15)<<4)|(b>>8),b&0xFF])
first=bytes([0x03,0x00,0x10,0x04,0x00,0xF0,0x05])+u12pair(40,55)+u12pair(150,157)+bytes([0x06])+u16(4)+u16(12)+bytes([0x01,0xFF])
spu_end=20+4+len(first)
spu=line*4+line*4+u16(0)+u16(spu_end)+first+u16(132)+u16(spu_end)+bytes([0x02,0xFF])
spu=u16(4+len(spu))+u16(20)+spu
pts=90000;pes_payload=bytes([0x20])+spu
pes=b'\x00\x00\x01\xbd'+u16(3+5+len(pes_payload))+bytes([0x81,0x80,5,0x21|((pts>>29)&0x0E),(pts>>22)&0xFF,0x01|((pts>>14)&0xFE),(pts>>7)&0xFF,0x01|((pts<<1)&0xFE)])+pes_payload
pack=b'\x00\x00\x01\xba'+bytes([0x44,0,4,0,4,1,0x01,0x89,0xC3,0xF8])
(a.output/'vobsub.sub').write_bytes(pack+pes)
(a.output/'vobsub.idx').write_text('# VobSub index file, v7 (do not modify this line!)\nsize: 320x180\npalette: 000000, ffffff, 000000, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080, 808080\nid: en, index: 0\ntimestamp: 00:00:01:000, filepos: 000000000\n')
commands+=[['-i',str(a.output/'tracks.mp4'),'-copyts','-i',str(a.output/'vobsub.idx'),'-map','0:v','-map','0:a:0','-map','1','-c','copy','-metadata:s:s:0','language=eng',str(a.output/'vobsub.mkv')],
 # MPEG-TS with two audio streams.
 ['-i',str(a.output/'tracks.mp4'),'-map','0:v','-map','0:a:0','-map','0:a:1','-c','copy','-metadata:s:a:0','language=eng','-metadata:s:a:1','language=fre',str(a.output/'tracks.ts')],
 # Fragmented MP4 routes through libavformat (exact demux timeline).
 ['-i',str(a.output/'tracks.mp4'),'-map','0:v','-map','0:a:0','-map','0:a:1','-c:v','libx264','-preset','ultrafast','-bf','0','-pix_fmt','yuv420p','-c:a','copy','-movflags','empty_moov+frag_keyframe','-metadata:s:a:0','language=eng','-metadata:s:a:0','title=English','-metadata:s:a:1','language=fre','-metadata:s:a:1','title=French',str(a.output/'tracks-fragmented.mp4')]]
for command in commands:subprocess.run([a.ffmpeg,'-v','error','-y',*command],check=True)
for asset in a.output.iterdir():shutil.copy2(asset,output/asset.name)
(output/'manifest.json').write_text(json.dumps({'commands':commands,'assets':{path.name:hashlib.sha256(path.read_bytes()).hexdigest() for path in a.output.iterdir() if path.suffix in ('.mp4','.mkv','.m4a')}},indent=2)+'\n')

workspace.cleanup()
