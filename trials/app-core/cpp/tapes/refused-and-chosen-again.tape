# 43c: a track that was refused is asked for again when a person chooses it again
> Open{source:{name:"/v/film.mkv",local:true,folder:true},memory:-,resume:0,text:[]}
= OpenSession{session:3,source:{name:"/v/film.mkv",local:true,folder:true},at:0,settings:{paused:false,volume:1,muted:false,rate:1,keep_pitch:true,audio:-,device:{id:0,pinned:false,name:"auto"},text:-,text_delay:0,audio_delay:0,picture:{turns:0,flip_h:false,flip_v:false,deinterlace:false},repeat:false}}
= ListFolder{path:"/v/film.mkv",neighbours:true}
= ReadTracks{source:"/v/film.mkv"}
= ReadBeside{source:"/v/film.mkv",also:""}
> Opened{session:3,entry:1,at:0,facts:{engine:Native,duration:1e+02,last:0,width:1.92e+03,height:1.08e+03,stored_width:0,stored_height:0,turns:0,hdr:false,audio:1,audio_asked:-,live:false,delays_audio:false,deinterlaces:false,repeats:false}}
> Tracks{source:"/v/film.mkv",known:true,audio:[{id:1,default:true,rank:1000,language:"fr"},{id:3,default:false,rank:1000,language:"de"},{id:5,default:false,rank:1000,language:"en"}],text:[],chapters:[]}
> ChooseAudio{id:5}
= OpenSession{session:5,source:{name:"/v/film.mkv",local:true,folder:true},at:0,settings:{paused:false,volume:1,muted:false,rate:1,keep_pitch:true,audio:5,device:{id:0,pinned:false,name:"auto"},text:-,text_delay:0,audio_delay:0,picture:{turns:0,flip_h:false,flip_v:false,deinterlace:false},repeat:false}}
= SaveMemory{source:"/v/film.mkv",memory:{audio:{id:5,place:2},text:Unset,text_delay:0,loop:-,volume:1,rate:1,turned:{turns:0,flip_h:false,flip_v:false}}}
> Opened{session:5,entry:1,at:0,facts:{engine:Native,duration:1e+02,last:0,width:1.92e+03,height:1.08e+03,stored_width:0,stored_height:0,turns:0,hdr:false,audio:1,audio_asked:5,live:false,delays_audio:false,deinterlaces:false,repeats:false}}
= Apply{session:5,settings:{paused:false,volume:1,muted:false,rate:1,keep_pitch:true,audio:1,device:{id:0,pinned:false,name:"auto"},text:-,text_delay:0,audio_delay:0,picture:{turns:0,flip_h:false,flip_v:false,deinterlace:false},repeat:false}}
= Tell{message:AudioRefused{id:5}}
= SaveMemory{source:"/v/film.mkv",memory:{audio:{id:1,place:0},text:Unset,text_delay:0,loop:-,volume:1,rate:1,turned:{turns:0,flip_h:false,flip_v:false}}}
> ChooseAudio{id:5}
= OpenSession{session:7,source:{name:"/v/film.mkv",local:true,folder:true},at:0,settings:{paused:false,volume:1,muted:false,rate:1,keep_pitch:true,audio:5,device:{id:0,pinned:false,name:"auto"},text:-,text_delay:0,audio_delay:0,picture:{turns:0,flip_h:false,flip_v:false,deinterlace:false},repeat:false}}
= SaveMemory{source:"/v/film.mkv",memory:{audio:{id:5,place:2},text:Unset,text_delay:0,loop:-,volume:1,rate:1,turned:{turns:0,flip_h:false,flip_v:false}}}
