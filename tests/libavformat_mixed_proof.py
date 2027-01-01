"""Independent ffmpeg video timestamps and retained PCM for two-track libavformat playback."""
import argparse,hashlib,json,pathlib,re,subprocess,tempfile
from fractions import Fraction
import numpy as np
p=argparse.ArgumentParser()
for name in ['audio-probe','ffmpeg','ffprobe','output']:p.add_argument('--'+name,required=True)
p.add_argument('--video-probe',help='leave out to compare the sound alone')
p.add_argument('--asset',action='append',required=True);p.add_argument('--equal-endpoints',action='store_true');a=p.parse_args();rows=[]
def run(command):
 r=subprocess.run(command,capture_output=True,text=True,timeout=900)
 assert r.returncode==0,(command,r.stderr);return r
with tempfile.TemporaryDirectory(prefix='wam-mixed-proof-',dir='/private/tmp') as tmp:
 root=pathlib.Path(tmp)
 for name in a.asset:
  asset=pathlib.Path(name);times=root/'times.txt'
  info=json.loads(run([a.ffprobe,'-v','error','-select_streams','v:0','-show_streams','-show_frames','-of','json',str(asset)]).stdout)
  tb=Fraction(info['streams'][0]['time_base'])
  expected=[(Fraction(f.get('best_effort_timestamp',f.get('pts')))*tb,Fraction(f.get('duration',f.get('pkt_duration')))*tb) for f in info['frames'] if f.get('media_type')=='video']
  video=run([a.video_probe,str(asset),str(times)]) if a.video_probe else None
  actual=[tuple(Fraction(x) for x in line.split()) for line in times.read_text().splitlines()] if video else []
  assert not video or actual==expected,(name,len(actual),len(expected),next(((i,x,y) for i,(x,y) in enumerate(zip(actual,expected)) if x!=y),None))
  reference=root/'reference.f32'
  audioInfo=json.loads(run([a.ffprobe,'-v','error','-select_streams','a:0','-show_streams','-of','json',str(asset)]).stdout)['streams'][0]
  downmix=['-af','pan=stereo|c0=c0|c1=c0'] if audioInfo['channels']==1 else ['-ac','2']
  run([a.ffmpeg,'-v','error','-y','-i',str(asset),'-map','0:a:0',*downmix,'-f','f32le',str(reference)])
  want=np.memmap(reference,dtype='<f4',mode='r').reshape(-1,2)
  rate=int(audioInfo['sample_rate'])
  # Where ffmpeg puts its first sample: after 0, and there is silence before it.
  heard=json.loads(run([a.ffprobe,'-v','error','-select_streams','a:0','-read_intervals','%+#8','-show_frames','-of','json',str(asset)]).stdout)['frames'][0]
  start=max(0,int(Fraction(heard.get('best_effort_timestamp',heard.get('pts')))*Fraction(audioInfo['time_base'])*rate+Fraction(1,2)))
  duration=Fraction(start+len(want),rate)
  videoEnd=max(t+d for t,d in expected)
  if a.equal_endpoints:assert videoEnd==duration,(name,videoEnd,duration)
  targets=['0','1','1/7',str(duration-Fraction(1,1000))]+([str(Fraction(start,2*rate)),str(Fraction(start+1,rate))] if start else [])
  cases=[];baseline=None
  for target in targets:
   pcm=root/'actual.f32';result=run([a.audio_probe,str(asset),str(pcm),target]);value=Fraction(target)*rate;first=max(start,-(-value.numerator//value.denominator))-start
   actualPcm=np.memmap(pcm,dtype='<f4',mode='r').reshape(-1,2)
   assert len(actualPcm)==len(want)-first,(name,target,len(actualPcm),len(want)-first)
   # Bound comparison workspace independently of movie duration.
   maximum=0.;squared=0.;samples=0
   for begin in range(0,len(actualPcm),48000):
    x=actualPcm[begin:begin+48000].astype('float64')-want[first+begin:first+begin+len(actualPcm[begin:begin+48000])]
    maximum=max(maximum,float(np.max(abs(x))));squared+=float(np.sum(x*x));samples+=x.size
   rms=(squared/samples)**.5
   if baseline is None:
    assert maximum<.002 and rms<.0001,(name,target,maximum,rms)
    baseline=actualPcm;exact=True
   else:
    # A seek that decodes from the origin must reproduce the baseline exactly.
    # Bounded AAC preroll differs only by decoder noise-substitution state.
    exact=int(re.search(r'\btrim=(\d+)',result.stderr).group(1))>=first
    for begin in range(0,len(actualPcm),48000):
     part=actualPcm[begin:begin+48000];base=baseline[first+begin:first+begin+len(part)]
     assert np.array_equal(part,base) if exact else np.max(np.abs(part-base))<.002,(name,target,'native seek differs from baseline slice')
   # The first second provides a bounded correlation window at each exact landing.
   count=min(48000,len(actualPcm));x=np.asarray(actualPcm[:count,0]);y=np.asarray(want[first:first+count,0]);lag_errors={str(lag):float(np.mean((x[max(lag,0):count+min(lag,0)]-y[max(-lag,0):count-max(lag,0)])**2)) for lag in [-2,-1,0,1,2]}
   if first==0:assert lag_errors['0']<=min(lag_errors.values())+1e-14,(name,target,lag_errors)
   cases.append(dict(target=target,start=start,first_frame=first,frames=len(actualPcm),max_error=maximum,rms=rms,alignment_frames=0,exact_baseline_slice=exact,reference_lag_errors=lag_errors,log=result.stderr))
   del actualPcm;pcm.unlink()
  rows.append(dict(asset=name,asset_sha256=hashlib.sha256(asset.read_bytes()).hexdigest(),video_end=str(videoEnd),audio_end=str(duration),endpoint_difference=str(videoEnd-duration),video_frames=len(expected),exact_pts=len(actual),exact_durations=len(actual),video_log=video.stdout+video.stderr if video else None,audio_frames=len(want),cases=cases))
  del want,baseline;reference.unlink()
  pathlib.Path(a.output).write_text(json.dumps(dict(video_probe_sha256=hashlib.sha256(pathlib.Path(a.video_probe).read_bytes()).hexdigest() if a.video_probe else None,audio_probe_sha256=hashlib.sha256(pathlib.Path(a.audio_probe).read_bytes()).hexdigest(),assets=rows),indent=2)+'\n')
print(json.dumps(rows,indent=2))
