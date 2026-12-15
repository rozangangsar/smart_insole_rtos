"""Load the original nested ZIP in memory. Do not extract subject or device IDs into reports."""
from pathlib import Path
import io, json, csv, zipfile, hashlib
from pressure_pipeline import parse_frames, packet_masks, select_recording

ROOT=Path(__file__).resolve().parent
ARCHIVE=Path.home()/'Downloads/Dataset smartinsole_capstone.zip'
DEFAULT_RESULTS=ROOT/'results'
GROUPS = 'BCDABABCAACABC'  # Same grouping, stripped of personal names.
FOLDS='CDAB'

def read_sessions(archive=ARCHIVE):
    if source_id(archive) != 'ae82978511eb5245628b472217e332def9f86d736e6703a9167b91e51ed0c3ce':
        raise ValueError("The anonymous session map requires the original ordered archive.")
    with zipfile.ZipFile(archive) as outer:
        for i, member in enumerate(x for x in outer.namelist() if x.lower().endswith('.zip')):
            with zipfile.ZipFile(io.BytesIO(outer.read(member))) as session:
                def text(suffix):
                    paths=[x for x in session.namelist() if x.split('/')[-1]==suffix]
                    if len(paths)!=1:raise ValueError(f'{suffix} missing or ambiguous')
                    return session.read(paths[0]).decode('utf-8-sig')
                meta=json.loads(text('metadata.json'))
                if meta['status']!='complete' or meta['samplingRateHz']!=50:
                    raise ValueError('Invalid session')
                owner=GROUPS[i]
                label,=[i for i,v in enumerate(('/Normal/','/Abnormal/')) if v in member]
                masks=packet_masks(csv.DictReader(io.StringIO(text('received_packets.csv'))))
                frames=parse_frames(csv.DictReader(io.StringIO(text('synchronized_frames.csv'))),masks)
                yield i+1,owner,label,frames

def save(path,rows):
    path=Path(path)
    path.parent.mkdir(exist_ok=True,parents=True)
    with path.open('w',encoding='utf-8-sig',newline='') as f:
        wr=csv.DictWriter(f,fieldnames=list(rows[0]))
        wr.writeheader();wr.writerows(rows)

def source_id(path=ARCHIVE):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

if __name__=='__main__':
    print('Source',source_id())
    rows=[]
    for sn,who,y,frames in read_sessions():
        s0=select_recording(frames,repair=False)
        s=select_recording(frames)
        q=s.quality
        rows.append(dict(session=sn,participant=who,label=y,strict=len(s0.valid_starts),strictMotion=len(s0.starts),**q))
        print(sn,who,y,'strict',len(s0.valid_starts),'fixed',len(s.valid_starts),'motion',len(s.starts),'observed',q['observedMotionSeconds'],'coverage',round(q['coveragePercent'],2),q['reason'])
    save(DEFAULT_RESULTS/'quality.csv',rows)
