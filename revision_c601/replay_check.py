"""Offline comparison for the released programs. No network, live sensor or patient input.

Create a de-identified test archive in a private working directory first.
The test instrumentation reads that file from the app's cache, not its session vault.
"""
import os, sys, json, csv, io, zipfile, argparse, hashlib, tempfile, shutil, math
from pathlib import Path
import numpy as np

HERE=Path(__file__).resolve().parent
def readrows(b):
    return list(csv.DictReader(io.StringIO(b.decode('utf-8-sig'))))
def write(rows,fields):
    with io.StringIO(newline='') as f:
        w=csv.DictWriter(f,fieldnames=fields,extrasaction='ignore',lineterminator='\n')
        w.writeheader()
        for r in rows:w.writerow(r)
        return f.getvalue()
def make_inputs(data,out):
    # Keep only what the two readers need. Drop names, MAC addresses, wall time,
    # calibration subject fields and the ground truth. Shift all timestamps and IDs.
    frames_cols=['host_synchronized_timestamp_ns']+[side+'_'+key for side in ('left','right')
            for key in ['valid','sequence','device_timestamp_us']+[f'fsr{i}'for i in range(1,9)]]
    packet_cols=['side','sequence','device_timestamp_us','sensor_valid_mask']
    with zipfile.ZipFile(out,'w',compression=zipfile.ZIP_DEFLATED) as dest,zipfile.ZipFile(data) as original:
        for j,item in enumerate(name for name in original.namelist() if name.endswith('.zip')):
            with zipfile.ZipFile(io.BytesIO(original.read(item))) as clip:
                samples=readrows(clip.read(next(k for k in clip.namelist() if k.endswith('synchronized_frames.csv'))))
                src=readrows(clip.read(next(k for k in clip.namelist() if k.endswith('received_packets.csv'))))
            folder='%02d/'%(j+1)
            start=int(samples[0]['host_synchronized_timestamp_ns'])
            masks={(a['side'],a['sequence'],a['device_timestamp_us']):int(a['sensor_valid_mask']) for a in src}
            packets=[]
            for index,row in enumerate(samples):
                row['host_synchronized_timestamp_ns']=int(row['host_synchronized_timestamp_ns'])-start+1000000000
                for s in ('left','right'):
                    key=(s.upper(),row[s+'_sequence'],row[s+'_device_timestamp_us'])
                    mask=masks.get(key,0)
                    row[s+'_sequence']=str(index)
                    row[s+'_device_timestamp_us']=str(20000*index)
                    packets.append(dict(side=s.upper(),sequence=index,device_timestamp_us=20000*index,sensor_valid_mask=mask))
            dest.writestr(folder+'metadata.json',json.dumps(dict(status='complete',samplingRateHz=50,subject='REPLAY',label='UNLABELLED')))
            dest.writestr(folder+'received_packets.csv',write(packets,packet_cols))
            dest.writestr(folder+'synchronized_frames.csv',write(samples,frames_cols))
    print('Prepared',j+1,'blinded recordings')
def run_pc(data,out):
    from postprocess import analyze_recording
    with zipfile.ZipFile(data) as z,zipfile.ZipFile(out,'w',compression=zipfile.ZIP_DEFLATED)as results:
        for sn in sorted({f.split('/')[0]for f in z.namelist()}):
            with tempfile.TemporaryDirectory(dir=out.parent)as d:
                p=Path(d)
                for f in ['metadata.json','synchronized_frames.csv','received_packets.csv']:
                    (p/f).write_bytes(z.read(sn+'/'+f))
                result=analyze_recording(p)
                dst=p/'analyses'/result['analysis_id']
                for f in ['result.json','events.csv','predictions.csv']:
                    results.writestr(sn+'/'+f,(dst/f).read_bytes())
                print(sn,result['windows'],result['status'],result['result'],result['quality']['reason'])
def compare(pc,hp,target):
    total=[];counts=0;events=0
    with zipfile.ZipFile(pc)as p,zipfile.ZipFile(hp)as h:
        assert sorted(p.namelist())==sorted(h.namelist())
        for sn in sorted({f.split('/')[0]for f in p.namelist()}):
            a,b=(json.loads(z.read(sn+'/result.json')) for z in (p,h))
            assert a['status']==b['status'],(sn,a['status'],b['status'])
            assert a['result']==b['label'] and a['model_version']==b['modelVersion']
            assert a['weights_sha256']==b['weights_sha256']
            assert a['normalization']==b['normalization'] and a['channelNames']==b['channelNames']
            assert a['qualityGate']==b['qualityGate']
            for k,v in a['quality'].items():
                assert v==b['quality'][k] or (type(v)==float and abs(v-b['quality'][k])<1e-6),(sn,k,v,b['quality'].get(k))
            pc_rows,hp_rows=(readrows(z.read(sn+'/predictions.csv')) for z in [p,h])
            p_events,h_events=(readrows(z.read(sn+'/events.csv')) for z in [p,h])
            assert len(pc_rows)==len(hp_rows)==a['windows']==b['windows']
            assert p_events==h_events,(sn,len(p_events),len(h_events),next(((x,y) for x,y in zip(p_events,h_events) if x!=y),None))
            assert a['fsm']['version']==b['fsm']['version']
            for foot in ['left','right']:
                for k,v in a['fsm'][foot].items():assert v==b['fsm'][foot].get(k),(sn,foot,k,v,b['fsm'][foot].get(k))
            assert a['fsm']['cycleAsymmetryPct']==b['fsm'].get('cycleAsymmetryPct')
            deltas=[]
            for x,y in zip(pc_rows,hp_rows):
                assert round(float(x['end_s'])*1e9)==int(y['window_end_ns'])-1000000000
                assert x['label']==y['prediction'],(sn,x,y)
                deltas.append(abs(float(x['abnormal_probability'])-float(y['abnormal_probability'])))
            err=max(deltas,default=0.)
            assert err<1e-5,(sn,err)
            overall=abs(a['abnormal_probability']-b['abnormalProbability']) if a['result'] else None
            events+=len(p_events)
            counts+=len(pc_rows)
            total.append(dict(session=sn,windows=len(pc_rows),interpolated=a['quality']['repairedFrames'],fsm_events=len(p_events),desktop=a['result'],android=b['label'],scoreDesktop=a['abnormal_probability'],scoreAndroid=b['abnormalProbability'],sessionError=overall,maxWindowError=err,weights_sha256=a['weights_sha256']))
    target.write_text(write(total,list(total[0])),encoding='utf-8-sig')
    print('Matched',len(total),'sessions',counts,'windows',events,'events',max(r['maxWindowError'] for r in total),'max window error',max((r['sessionError'] or 0)for r in total),'max session error')
if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('--work',type=Path,required=True)
    ap.add_argument('--desktop',type=Path,default=Path.home()/'source/repos/CAPSTONE-Komputer')
    ap.add_argument('--archive',type=Path,default=Path.home()/'Downloads/Dataset smartinsole_capstone.zip')
    ap.add_argument('action',choices=['prepare','desktop','compare'])
    args=ap.parse_args();work=args.work;work.mkdir(exist_ok=True,parents=True)
    sys.path.insert(0,str(args.desktop.resolve()))
    fixture=work/'d07-parity-v2.zip'
    if args.action=='prepare':make_inputs(args.archive,fixture)
    if args.action=='desktop':run_pc(fixture,work/'pc_results.zip')
    if args.action=='compare':compare(work/'pc_results.zip',work/'phone_results.zip',HERE/'results/parity.csv')
