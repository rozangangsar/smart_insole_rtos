from pathlib import Path
import sys, json, csv, io, zipfile, hashlib
sys.path.insert(0, r'C:\Users\ROZAN\source\repos\CAPSTONE-BMI\.research-deps')
import numpy as np
import torch
from torch import nn
from sklearn.metrics import accuracy_score, balanced_accuracy_score, precision_score, recall_score, f1_score, confusion_matrix

torch.set_num_threads(4)
archive=Path(r'C:\Users\ROZAN\Downloads\Dataset smartinsole_capstone.zip')
out=Path('pressure15_capstone_model');out.mkdir(exist_ok=True)
channels=[f'{side}_fsr{i}' for side in ('left','right') for i in range(1,9) if not(side=='right' and i==6)]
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
    for side,required in [('left',255),('right',223)]:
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
assert X.ndim==3 and X.shape[1:]==(100,15) and torch.isfinite(X).all()
class PressureCnn(nn.Module):
 def __init__(self):
  super().__init__();self.conv=nn.Conv1d(15,8,5);self.pool=nn.AdaptiveAvgPool1d(4);self.fc=nn.Linear(32,2)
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

from sklearn.ensemble import RandomForestClassifier
from xgboost import XGBClassifier
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from sklearn.metrics import ConfusionMatrixDisplay
import joblib
out=Path('pressure15_capstone_model/comparison');out.mkdir(exist_ok=True)
a=X.numpy()
features=np.concatenate([a.mean(1),a.std(1),np.percentile(a,5,axis=1),np.percentile(a,95,axis=1),np.sqrt((a*a).mean(1)),np.abs(np.diff(a,axis=1)).mean(1)],axis=1)
assert np.isfinite(features).all()
cnn_rows=list(csv.DictReader(open('pressure15_capstone_model/oof_predictions.csv')))
assert len(cnn_rows)==len(Y)
assert all(int(r['session_index'])==ids[i] and int(r['label'])==int(Y[i]) and r['subject']==groups[i] for i,r in enumerate(cnn_rows))
all_scores={'CNN':np.array([float(r['abnormal_probability']) for r in cnn_rows])}
def weights_for(indices):
 counts={p:sum(groups[indices]==p) for p in set(groups[indices])}
 w=np.array([1/counts[groups[i]] for i in indices])
 for c in (0,1):w[Y[indices].numpy()==c]/=w[Y[indices].numpy()==c].sum()
 return w/w.mean()
for name in ('Random Forest','XGBoost'):
 scores=np.zeros(len(Y))
 for person in sorted(set(groups)):
  train_ids=np.flatnonzero(groups!=person);test_ids=np.flatnonzero(groups==person)
  model=RandomForestClassifier(n_estimators=300,max_depth=8,min_samples_leaf=3,n_jobs=4,random_state=42) if name=='Random Forest' else XGBClassifier(n_estimators=200,max_depth=3,learning_rate=.03,min_child_weight=5,reg_lambda=10,subsample=.8,colsample_bytree=.8,n_jobs=4,random_state=42,tree_method='hist')
  model.fit(features[train_ids],Y[train_ids].numpy(),sample_weight=weights_for(train_ids))
  scores[test_ids]=model.predict_proba(features[test_ids])[:,1]
  joblib.dump(model,out/(name.replace(' ','_')+'_'+person+'.joblib'))
 all_scores[name]=scores
 print('Finished',name,flush=True)
def metrics(y,p):
 return dict(accuracy=accuracy_score(y,p),balancedAccuracy=balanced_accuracy_score(y,p),precisionAbnormal=precision_score(y,p,zero_division=0),recallAbnormal=recall_score(y,p,zero_division=0),macroF1=f1_score(y,p,average='macro'),confusion=confusion_matrix(y,p,labels=[0,1]).tolist())
report={}
for name,scores in all_scores.items():
 session_y=[v['label'] for v in sessions if v['windows']]
 session_scores=[float(scores[ids==i].mean()) for i,v in enumerate(sessions) if v['windows']]
 report[name]={'window':metrics(Y.numpy(),scores>=.5),'session':metrics(session_y,np.array(session_scores)>=.5),'sessionScores':session_scores}
fig,axs=plt.subplots(2,3,figsize=(13,8))
for col,name in enumerate(('Random Forest','XGBoost','CNN')):
 for row,level in enumerate(('window','session')):
  cm=np.array(report[name][level]['confusion'])
  ConfusionMatrixDisplay(cm,display_labels=['NORMAL','ABNORMAL']).plot(ax=axs[row,col],colorbar=False,cmap='Blues',values_format='d')
  axs[row,col].set_title(name+' | '+('2-second windows' if row==0 else 'recordings'))
fig.suptitle('Own smart-insole dataset | held-out participant predictions',fontsize=15)
fig.tight_layout(rect=(0,0,1,.95))
for ext in ('png','svg'):fig.savefig(out/('confusion_matrices.'+ext),dpi=180)
fig,axs=plt.subplots(1,2,figsize=(15,6))
keys=['accuracy','balancedAccuracy','precisionAbnormal','recallAbnormal','macroF1']
labels=['Accuracy','Balanced\naccuracy','Precision\nabnormal','Recall\nabnormal','Macro F1']
for ax,level in zip(axs,('window','session')):
 for i,(name,color) in enumerate(zip(('Random Forest','XGBoost','CNN'),('#2563eb','#0d9488','#d97706'))):
  vals=[100*report[name][level][k] for k in keys]
  bars=ax.bar(np.arange(5)+(i-1)*.25,vals,.23,label=name,color=color);ax.bar_label(bars,fmt='%.1f',fontsize=8,padding=3)
 ax.set_xticks(np.arange(5),labels);ax.set_ylim(0,110);ax.set_yticks(range(0,101,20));ax.set_ylabel('Score (%)');ax.set_title('Per '+level);ax.grid(axis='y',alpha=.2);ax.set_axisbelow(True)
axs[0].legend(loc='upper left',ncol=3,fontsize=8)
fig.suptitle('15 pressure channels | 50 Hz | 2-second windows | same participant splits')
fig.tight_layout(rect=(0,.06,1,.94));fig.text(.5,.025,'14 recordings, 4 participants. Labels follow collection folders. No external test set; fixed RF/XGBoost configurations.',ha='center',fontsize=10)
for ext in ('png','svg'):fig.savefig(out/('metrics.'+ext),dpi=180)
(out/'results.json').write_text(json.dumps(report,indent=2))
print(json.dumps(report,indent=2))
