from data import read_sessions
from pathlib import Path
def dump(dest):
    folder=Path(dest)
    folder.mkdir(exist_ok=True,parents=True)
    for sn,g,y,frames in read_sessions():
        with (folder/f'{sn:02}.txt').open('w') as f:
            for t,l,r in frames:
                print(t,*[','.join(map(str,v)) if v is not None else '-' for v in (l,r)],file=f)
if __name__=='__main__':
    import sys
    dump(sys.argv[1])
