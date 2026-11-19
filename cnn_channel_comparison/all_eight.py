from pathlib import Path
import sys, json, csv, io, zipfile, hashlib
sys.path.insert(0, r'C:\Users\ROZAN\source\repos\CAPSTONE-BMI\.research-deps')
import numpy as np
import torch
from torch import nn
from sklearn.metrics import accuracy_score, balanced_accuracy_score, precision_score, recall_score, f1_score, confusion_matrix

torch.set_num_threads(4)
archive=Path(r'C:\Users\ROZAN\Downloads\Dataset smartinsole_capstone.zip')
out=Path('cnn_channel_comparison/all_eight');out.mkdir(exist_ok=True)
channels=[f'{side}_fsr{i}' for side in ('left','right') for i in [1, 2, 3, 4, 5, 6, 7, 8]]
windows=[]; labels=[]; owners=[]; session_ids=[]; sessions=[]
with zipfile.ZipFile(archive) as outer:
 for filename in outer.namelist():
  with zipfile.ZipFile(io.BytesIO(outer.read(filename))) as z:
   def read(suffix):return z.read(next(n for n in z.namelist() if n.endswith(suffix))).decode('utf-8-sig')
   meta=json.loads(read('metadata.json')); subject=next(p for p in ('rozan','suci','danis','haikal') if p in meta['subjectId'].lower())
   label=int('/Abnormal/' in filename)
   packets=list(csv.DictReader(io.StringIO(read('received_packets.csv'))))
   masks={(r['side'],r['sequence'],r['device_timestamp_us']):int(r['sensor_valid_mask']) for r in packets}
   rows=list(csv.DictReader(io.StringIO(read('synchronized_frames.csv'))))
   x=np.array([[float(r[k]) if r[k] else np.nan for k in channels] for r in rows],dtype=np.float32)
   t=np.array([int(r['host_synchronized_timestamp_ns']) for r in rows])
   valid=[]
   for r in rows:
    good=True
    for side,required in [('left',255),('right',255)]:
     mask=masks.get((side.upper(),r[f'{side}_sequence'],r[f'{side}_device_timestamp_us']),0)
     good &= r[f'{side}_valid']=='true' and mask & required == required
    valid.append(good)
   valid=np.array(valid)&np.isfinite(x).all(1)
   start_count=len(windows)
   for i in range(0,len(rows)-99,25):
    if not valid[i:i+100].all() or np.any(np.diff(t[i:i+100])!=20_000_000):continue
    a=x[i:i+100];windows.append((a-a.mean(0))/2000.0);labels.append(label);owners.append(subject);session_ids.append(len(sessions))
   sessions.append(dict(file=filename,subject=subject,label=label,windows=len(windows)-start_count))
X=torch.tensor(np.array(windows));Y=torch.tensor(labels);groups=np.array(owners);ids=np.array(session_ids)
assert X.ndim==3 and X.shape[1:]==(100,16) and torch.isfinite(X).all()
class PressureCnn(nn.Module):
 def __init__(self):
  super().__init__();self.conv=nn.Conv1d(16,8,5);self.pool=nn.AdaptiveAvgPool1d(4);self.fc=nn.Linear(32,2)
 def forward(self,x):return self.fc(self.pool(torch.relu(self.conv(x.transpose(1,2)))).flatten(1))
def train(indices,seed):
 torch.manual_seed(seed);model=PressureCnn();optimizer=torch.optim.AdamW(model.parameters(),lr=.003,weight_decay=.01)
 counts={p:sum(groups[indices]==p) for p in set(groups[indices])}
 weights=torch.tensor([1/counts[groups[i]] for i in indices],dtype=torch.float32)
 for c in (0,1):weights[Y[indices]==c]/=weights[Y[indices]==c].sum()
 weights/=weights.sum()
 for epoch in range(250):
  optimizer.zero_grad();loss=(nn.functional.cross_entropy(model(X[indices]),Y[indices],reduction='none')*weights).sum();loss.backward();optimizer.step()
 model.eval();return model
scores=np.zeros(len(Y));folds=[]
for fold,person in enumerate(sorted(set(groups))):
 train_ids=np.flatnonzero(groups!=person);test_ids=np.flatnonzero(groups==person)
 assert not set(groups[train_ids]) & set(groups[test_ids])
 model=train(train_ids,42+fold)
 with torch.no_grad():scores[test_ids]=torch.softmax(model(X[test_ids]),1)[:,1].numpy()
 torch.save(model.state_dict(),out/f'heldout_{person}.pt');folds.append(dict(testSubject=person,trainSubjects=sorted(set(groups[train_ids])),testWindows=len(test_ids)))
 print('Finished held-out participant',person,flush=True)
def metrics(y,p):return dict(accuracy=accuracy_score(y,p),balancedAccuracy=balanced_accuracy_score(y,p),precisionAbnormal=precision_score(y,p,zero_division=0),recallAbnormal=recall_score(y,p,zero_division=0),macroF1=f1_score(y,p,average='macro'),confusion=confusion_matrix(y,p,labels=[0,1]).tolist())
for i,s in enumerate(sessions):s['heldOutScore']=float(scores[ids==i].mean()) if s['windows'] else None
usable=[s for s in sessions if s['windows']]
model=train(np.arange(len(Y)),42)
with torch.no_grad():fit_scores=torch.softmax(model(X),1)[:,1].numpy()
metadata=dict(modelVersion='capstone-all_eight-v1',samplingRate=50,inputLength=100,stride=25,channelNames=channels,excludedChannels=[f'{side}_fsr{i}' for side in ('left','right') for i in range(1,9) if f'{side}_fsr{i}' not in channels],scale=2000,preprocessing='per-window channel mean subtraction; divide by 2000',classNames=['NORMAL','ABNORMAL'],decisionThreshold=.5,architecture='Conv1d(16,8,5), ReLU, AdaptiveAvgPool1d(4), Linear(32,2), softmax',weights={k:v.tolist() for k,v in model.state_dict().items()},sourceSha256=hashlib.sha256(archive.read_bytes()).hexdigest(),labelSource='Normal/Abnormal folders in user archive',epochs=250)
(out/'model.json').write_text(json.dumps(metadata));torch.save(model.state_dict(),out/'weights.pt')
report=dict(sessions=sessions,folds=folds,windows=len(Y),windowEvaluation=metrics(Y.numpy(),scores>=.5),sessionEvaluation=metrics([s['label'] for s in usable],[s['heldOutScore']>=.5 for s in usable]),trainingFit=metrics(Y.numpy(),fit_scores>=.5),limitations=['Session-level labels apply to all accepted windows including possible pauses','Only four participants; no external test set','Channel numbering follows supplied CSV','No gap interpolation; sensor masks checked against received packets'])
(out/'report.json').write_text(json.dumps(report,indent=2))
with (out/'oof_predictions.csv').open('w',newline='') as f:
 w=csv.writer(f);w.writerow(['session_index','subject','label','abnormal_probability'])
 for i,p in enumerate(scores):w.writerow([int(ids[i]),groups[i],int(Y[i]),float(p)])
print(json.dumps({k:v for k,v in report.items() if k not in ('sessions','folds')},indent=2))
