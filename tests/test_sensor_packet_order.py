"""Check the actual C mapping against operator-confirmed channel labels."""
from pathlib import Path
import subprocess
import os
import tempfile

root=Path(__file__).resolve().parents[1]
source=(root/'main/smart_insole_rtos.c').read_text()
start=source.index('#ifdef INSOLE_SIDE_LEFT',source.index('static void read_fdc_frame'))
end=source.index('#endif',start)+len('#endif')
mapping=source[start:end]
folder=Path(tempfile.mkdtemp(prefix='insole-mapping-'))
for side,expected in [('LEFT',[4,5,6,7,0,1,2,3]),('RIGHT',[3,2,1,0,7,6,5,4])]:
    c=folder/f'test_{side}.c'
    c.write_text('#include <stdint.h>\n#include <assert.h>\n'+
                 ('#define INSOLE_SIDE_LEFT\n' if side=='LEFT' else '')+
                 'int main(void){uint8_t expected[8]={'+','.join(map(str,expected))+'};\n'+
                 'for(uint8_t board=0;board<2;board++)for(uint8_t ch=0;ch<4;ch++){\n'+mapping+
                 '\nassert(index==expected[board*4+ch]);}return 0;}')
    binary=folder/f'test_{side}.exe'
    subprocess.run([os.environ.get('CC', 'gcc'),str(c),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
print('PASS LEFT mapping preserved; RIGHT 1/8, 2/7, 3/6, 4/5 swapped')
