import os,pathlib,subprocess,sys,tempfile
framework=pathlib.Path(sys.argv[1]);scratch=pathlib.Path(os.environ.get('WAM_TEST_SCRATCH','/private/tmp/wam-wamkit-scratch'));scratch.mkdir(exist_ok=True)
sdk=subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()
def clang(language,source,flags):
 subprocess.run(['xcrun','clang','-fsyntax-only','-Werror','-isysroot',sdk,'-F',str(framework.parent),'-x',language,*flags,'-'],input=source,text=True,check=True)
with tempfile.TemporaryDirectory(dir=scratch,prefix='headers-') as directory:
 for language,source,flags in [('c','#include <WAMKit/WAMKit.h>\n#include <WAMKit/WAMKitObjC.h>\nint main(void){wam_time_t t={1001,30000,0};return t.timescale==0;}\n',['-std=c11']),('objective-c','#import <WAMKit/WAMKitObjC.h>\nvoid use(WAMPlayer *p){WAMPresentationView *v=p.presentationView;(void)v;}\n',['-fobjc-arc'])]:
  clang(language,source,flags)
 # Every public header compiles alone, first, in each language a host may use.
 strict=['-Wall','-Wextra','-pedantic','-Wno-empty-translation-unit']
 for header in ('WAMKit.h','WAMCaption.h','WAMKitObjC.h'):
  for language,flags in [('c',['-std=c11']),('c++',['-std=c++17']),('objective-c',['-fobjc-arc']),('objective-c++',['-fobjc-arc','-std=c++17'])]:
   clang(language,f'#include <WAMKit/{header}>\n#include <WAMKit/{header}>\n',strict+flags)
 # The frozen v1 layout: sizes, offsets, enum values and prototypes.
 layout=pathlib.Path(__file__).with_name('wamkit_abi_layout.c').read_text()
 clang('c',layout,['-std=c11','-Wno-unused-const-variable'])
 swift=pathlib.Path(directory)/'Import.swift';swift.write_text('import WAMKit\nlet t = wam_time_t(value: 1001, timescale: 30000, reserved: 0)\nlet captionCreate = wam_caption_create_v1\n')
 subprocess.run(['xcrun','swiftc','-typecheck','-sdk',sdk,'-F',str(framework.parent),'-module-cache-path',str(pathlib.Path(directory)/'modules'),str(swift)],check=True)
print('C11, C++17, Objective-C(++) and Swift imports passed without Qt or C++ search paths; each header is self-contained; ABI v1 layout is frozen')
