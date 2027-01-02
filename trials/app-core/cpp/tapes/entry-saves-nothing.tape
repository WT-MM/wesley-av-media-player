# 53: a loop that goes with its entry is not taken out of the record
> Open{source:{name:"/v/list.m3u",local:true,folder:true},memory:-,resume:0,text:[]}
= OpenSession{session:3,source:{name:"/v/list.m3u",local:true,folder:true},at:0,settings:{paused:false,volume:1,muted:false,rate:1,keep_pitch:true,audio:-,device:{id:0,pinned:false,name:"auto"},text:-,text_delay:0,audio_delay:0,picture:{turns:0,flip_h:false,flip_v:false,deinterlace:false},repeat:false}}
= ListFolder{path:"/v/list.m3u",neighbours:true}
= ReadTracks{source:"/v/list.m3u"}
= ReadBeside{source:"/v/list.m3u",also:""}
> Opened{session:3,entry:1,at:0,facts:{engine:Mpv,duration:1e+02,last:0,width:1.92e+03,height:1.08e+03,stored_width:0,stored_height:0,turns:0,hdr:false,audio:1,audio_asked:-,live:true,delays_audio:true,deinterlaces:true,repeats:true}}
> LoopRange{a:0,b:2e+01}
= Tell{message:Loop{change:Set}}
= SaveMemory{source:"/v/list.m3u",memory:{audio:-,text:Unset,text_delay:0,loop:{a:0,b:2e+01},volume:1,rate:1,turned:{turns:0,flip_h:false,flip_v:false}}}
> Opened{session:3,entry:2,at:0,facts:{engine:Mpv,duration:6e+01,last:0,width:1.92e+03,height:1.08e+03,stored_width:0,stored_height:0,turns:0,hdr:false,audio:1,audio_asked:-,live:true,delays_audio:true,deinterlaces:true,repeats:true}}
