"""LOSO study for the D-07 revision. No access to hardware or saved app sessions."""
from pathlib import Path
import argparse, csv, json, time, os, hashlib, platform
import numpy as np
import torch
from torch import nn
from data import read_sessions, save, source_id, FOLDS, DEFAULT_RESULTS, ARCHIVE
from pressure_pipeline import (CHANNELS, RATE, LENGTH, STRIDE, select_recording,
                               normalized, selected, contract, RMS_GAIN, RMS_FLOOR)
MODEL_NAME="capstone-15-rms-v2"
PREPROCESS="per_channel_centered_rms"
# Primary candidate was chosen before this run, following the exploratory C analysis.
# Control blocks keep all other stages fixed. _all omits the motion filter.
VARIANTS=[
    ('fixed_strict_all',False,False,'fixed'),
    ('rms_strict_all',False,False,'rms'),
    ('rms_repair_all',True,False,'rms'),
    ('rms_strict_motion',False,True,'rms'),
    ('fixed',True,True,'fixed'),
    ('z_score',True,True,'z'),
    ('minmax',True,True,'minmax'),
    ('robust',True,True,'robust'),
    ('z_scaled',True,True,'z_scaled'),
    ('rms',True,True,'rms'),
]
NAMES=[v[0] for v in VARIANTS]
class Net(nn.Module):
    def __init__(self):
        super().__init__()
        self.conv=nn.Conv1d(15,8,5)
        self.pool=nn.AdaptiveAvgPool1d(4)
        self.fc=nn.Linear(32,2)
    def forward(self,x):
        return self.fc(self.pool(torch.relu(self.conv(x.transpose(1,2)))).flatten(1))
def transform(x,kind):
    if kind=='rms':return normalized(x)
    if kind=='fixed':
        a=selected(x)
        return (a-a.mean(0))/2000.
    a=selected(x).astype(float)
    if kind=='minmax':
        span=np.ptp(a,axis=0)
        return np.divide(a-(a.max(0)+a.min(0))/2,span,out=np.zeros_like(a),where=span>1e-6)
    if kind=='robust':
        q25,q50,q75=np.percentile(a,[25,50,75],axis=0)
        return (a-q50)/np.maximum(q75-q25,RMS_FLOOR)
    assert kind in ('z','z_scaled')
    return (a-a.mean(0))/np.maximum(a.std(0),1e-6)*(.2 if kind=='z_scaled' else 1)
def data(archive):
    saved=[];qual=[]
    for sn,g,y,frames in read_sessions(archive):
        sel=[select_recording(frames,repair=flag) for flag in (False,True)]
        for q,flag in zip(sel,(0,1)):
            qual.append(dict(session=sn,group=g,label=y,repair=flag,**q.quality))
        saved.append((sn,g,y,sel))
    return saved,qual
def windows(ds,repair,motion,kind):
    xs=[];sessions=[];groups=[];labels=[];starts=[]
    for sn,g,y,sels in ds:
        sel=sels[int(repair)]
        if motion and not sel.quality['accepted']: continue
        for t in (sel.starts if motion else sel.valid_starts):
            xs.append(transform(sel.values[t:t+LENGTH],kind))
            sessions.append(sn);groups.append(g);labels.append(y);starts.append(t)
    x=torch.tensor(np.stack(xs),dtype=torch.float32)
    assert torch.isfinite(x).all()
    return x,np.array(sessions),np.array(groups),np.array(labels),np.array(starts)
def fit(x,g,y,indices,seed):
    torch.manual_seed(seed)
    model=Net()
    opt=torch.optim.AdamW(model.parameters(),lr=.003,weight_decay=.01)
    a=x[indices].contiguous()
    b=torch.tensor(y[indices],dtype=torch.long)
    count={v:sum(g[indices]==v) for v in sorted(set(g[indices]))}
    weights=torch.tensor([1/count[g[i]] for i in indices],dtype=torch.float32)
    if set(np.unique(y[indices]))!={0,1}:raise ValueError('Training needs two classes')
    for c in [0,1]:weights[b==c]/=weights[b==c].sum()
    weights/=weights.sum()
    for ep in range(250):
        opt.zero_grad()
        loss=(nn.functional.cross_entropy(model(a),b,reduction='none')*weights).sum()
        if not torch.isfinite(loss):raise ValueError('Non-finite objective')
        loss.backward()
        opt.step()
    return model.eval()
def evaluate(truth,p):
    pred=p>=.5
    a=truth==1
    tp=int(sum(pred&a));tn=int(sum(~pred&~a));fp=int(sum(pred&~a));fn=int(sum(~pred&a))
    return dict(n=len(a),correct=tn+tp,tp=tp,tn=tn,fp=fp,fn=fn,accuracy=(tp+tn)/len(a),
      recall=tp/(tp+fn),specificity=tn/(tn+fp),balanced=(tp/(tp+fn)+tn/(tn+fp))/2,
      macroF1=(tp/(2*tp+fp+fn)+tn/(2*tn+fn+fp)))
def meta(model,samples,subjects,ns,source,seed,purpose):
    return dict(modelVersion=MODEL_NAME,samplingRate=RATE,inputLength=LENGTH,stride=STRIDE,
        channelNames=list(CHANNELS),excludedChannels=['right_fsr6'],preprocessing=PREPROCESS,
        normalization=dict(method=PREPROCESS,denominatorFloor=RMS_FLOOR,gain=RMS_GAIN),
        qualityGate=contract(),classNames=['NORMAL','ABNORMAL'],decisionThreshold=.5,
        architecture='Conv1d(15,8,5), ReLU, AdaptiveAvgPool1d(4), Linear(32,2), softmax',
        purpose=purpose,sourceLayout='bilateral pressure',networkInputLength=LENGTH,
        trainingParticipantCount=subjects,trainingSessionCount=ns,trainingWindowCount=samples,
        sourceSha256=source,seed=seed,epochs=250,
        weights={k:v.detach().tolist()for k,v in model.state_dict().items()})
def save_model(path,item):
    path.parent.mkdir(exist_ok=True,parents=True)
    path.write_text(json.dumps(item,ensure_ascii=True,separators=(',',':'),allow_nan=False)+'\n',encoding='utf8')
def main():
    cli=argparse.ArgumentParser()
    cli.add_argument('--archive',type=Path,default=ARCHIVE)
    cli.add_argument('--out',type=Path,default=DEFAULT_RESULTS)
    cli.add_argument('--folds',default=10,type=int,help='number of repeats of four-fold LOSO')
    cli.add_argument('--threads',default=2,type=int)
    cli.add_argument('--export',action='store_true',help='train the predeclared deployment candidate with all accepted sessions')
    cli.add_argument('--only',nargs='+',choices=NAMES)
    cfg=cli.parse_args()
    torch.set_num_threads(cfg.threads);torch.set_num_interop_threads(1)
    torch.use_deterministic_algorithms(True)
    folder=cfg.out
    folder.mkdir(parents=True,exist_ok=True)
    digest=source_id(cfg.archive)
    ds,quality=data(cfg.archive)
    save(folder/'quality_by_repair.csv',quality)
    if cfg.export:
        x,ids,groups,y,starts=windows(ds,True,True,'rms')
        seed=42
        if len(set(ids))!=len(ds):raise ValueError("Review rejected sessions before exporting")
        net=fit(x,groups,y,np.arange(len(y)),seed)
        payload=meta(net,len(y),len(set(groups)),len(set(ids)),digest,seed,'RESEARCH_PROTOTYPE')
        save_model(folder/'deployment/pressure15.json',payload)
        print("Export",len(y),len(set(ids)),len(set(groups)),flush=True)
        return
    run=dict(source=digest,parameters=contract(),candidates=VARIANTS,seedOffsets=list(range(0,cfg.folds*10,10)),foldOrder=FOLDS,torch=torch.__version__,numpy=np.__version__,python=platform.python_version(),threads=cfg.threads,platform=platform.platform(),runtime_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),pipeline_sha256=hashlib.sha256(Path(__import__('pressure_pipeline').__file__).read_bytes()).hexdigest())
    manifest=folder/'run.json'
    if manifest.exists() and json.loads(manifest.read_text())!=json.loads(json.dumps(run)):raise ValueError('Choose a new --out for changed protocol')
    manifest.write_text(json.dumps(run,indent=2))
    loaded={}
    for key,repair,motion,method in VARIANTS:
        if cfg.only and key not in cfg.only:continue
        x,ids,groups,y,starts=windows(ds,repair,motion,method)
        print(key,len(x),len(set(ids)),int(y.sum()),flush=True)
        loaded[key]=(x,ids,groups,y,starts)
    for rep,offset in enumerate(run['seedOffsets']):
        for key,(x,ids,g,y,t) in loaded.items():
            target=folder/'runs'/f'{rep:02d}_{key}.json'
            if target.exists():continue
            ts=time.monotonic()
            probs=np.full(len(y),np.nan)
            for j,who in enumerate(FOLDS):
                tr=np.flatnonzero(g!=who);te=np.flatnonzero(g==who)
                assert not set(g[tr])&set(g[te]) and len(te)
                assert not set(ids[tr])&set(ids[te])
                net=fit(x,g,y,tr,42+offset+j)
                with torch.no_grad():probs[te]=torch.softmax(net(x[te]),1)[:,1].numpy()
                if key=='rms' and rep==0:
                    save_model(folder/'folds'/f'test_{who}.json',meta(net,len(tr),len(set(g[tr])),len(set(ids[tr])),digest,42+offset+j,'HELD_OUT_REPLAY'))
            if not np.isfinite(probs).all():raise ValueError('Missing out-of-fold predictions')
            sessions=[]
            for n in np.unique(ids):
                k=ids==n
                sessions.append(dict(session=int(n),participant=g[k][0],label=int(y[k][0]),score=float(probs[k].mean()),n=int(k.sum())))
            m=evaluate(np.array([v['label']for v in sessions]),np.array([v['score']for v in sessions]))
            item=dict(variant=key,repeat=rep,offset=offset,sessions=sessions,session=m,window=evaluate(y,probs))
            if rep==0:
                save(folder/'oof'/f'{key}.csv',[dict(session=n,participant=who,label=label,frame_start=start,abnormal_probability=p)for n,who,label,start,p in zip(ids,g,y,t,probs)])
            target.parent.mkdir(parents=True,exist_ok=True)
            target.write_text(json.dumps(item,separators=(',',':'),allow_nan=False))
            print(rep,key,'correct',m['correct'],'FN',m['fn'],'FP',m['fp'],round(time.monotonic()-ts,1),flush=True)
if __name__=='__main__':main()
