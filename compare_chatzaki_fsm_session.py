from pathlib import Path
import sys,json,csv,itertools
from collections import defaultdict
base=Path(r'C:\Users\ROZAN\source\repos\CAPSTONE-BMI');sys.path.insert(0,str(base/'.research-deps'))
import numpy as np
from sklearn.tree import DecisionTreeClassifier
from sklearn.metrics import balanced_accuracy_score, confusion_matrix,f1_score
regions=((1,2),(5,6),(16,),(3,4),(9,),(14,),(13,),(7,8))
out=Path('dataset/chatzaki_fsm_cnn');out.mkdir(exist_ok=True)
cache={};runs=[]
def feature(file,frac,rule):
 key=file,frac,rule
 if key in cache:return cache[key]
 if file not in cache:
  c=np.load(base/'cache'/(Path(file).stem+'.npz'));a=c['a'];t=a[:,0];speed=next(s for s in ['slow','norm','high'] if '1'+s in file);ids=np.flatnonzero(np.isfinite(a[:,1:23]).all(1)&np.isfinite(a[:,26:48]).all(1)&(c['activity']==dict(slow='WAS',norm='WAL',high='WAF')[speed]))
  parts=[v for v in np.split(ids,np.flatnonzero((np.diff(ids)>1)|(np.diff(t[ids])>.015))+1) if len(v)>=206];cache[file]=[(t[v][3:-3],np.array([np.convolve(a[v][:,[o+i for i in reg]].mean(1),np.ones(7)/7,'valid') for o in (0,25) for reg in regions]).T) for v in parts]
 feats=[]
 for side in (0,1):
  periods=[];ev=bad=air=n=0
  for t,x in cache[file]:
   x=x[:,side*8:side*8+8];lo,hi=np.percentile(x,[5,95],axis=0);on=np.maximum(.05,lo+frac*(hi-lo));off=np.maximum(.025,lo+.65*frac*(hi-lo))
   idx=np.arange(len(x))[:,None]; active=np.maximum.accumulate(np.where(x>on,idx,-1),axis=0)>np.maximum.accumulate(np.where(x<=off,idx,-1),axis=0)
   heel=active[:,0];front=(active[:,2]|active[:,4]) if rule=='OR35' else active[:,[2,4,5]].all(1)
   contact=active[:,[0,2,4,5]].any(1) if rule=='AND4' else active[:,([0,1,2,3,4,6,7] if rule=='OR35' else range(8))].any(1)
   st=np.select([heel&front,heel,front,contact],[2,1,3,4],default=0);i=np.flatnonzero(np.diff(st))+1;u=st[i-1];v=st[i];ev+=len(i);bad+=sum(~((v==(u+1)%4)&(u<4)));hs=t[i[(u==0)&(v==1)]];dt=np.diff(hs);periods.extend(dt[(dt>.4)&(dt<4)]);air+=sum(st==0);n+=len(t)
  feats.extend([np.median(periods) if periods else 0,np.std(periods)/np.mean(periods) if periods else 0,bad/max(ev,1),air/max(n,1)])
 cache[key]=feats;return feats
for task in ['S_vs_PD','EL_vs_PD']:
 rows=list(csv.DictReader((base/'Optimized'/f'{task}_CNN_oof.csv').open(encoding='utf-8-sig')));by=defaultdict(list)
 for r in rows:by[r['file']].append(r)
 files=list(by);g=np.array([by[f][0]['subject'] for f in files]);y=np.array([by[f][0]['true']=='PD' for f in files]);models={'CNN':[np.mean([float(r['p_PD']) for r in by[f]])>=float(by[f][0]['threshold']) for f in files]}
 for rule in ['OR35','AND8','AND4']:
  pred=np.zeros(len(y),bool)
  for fold in range(3):
   spl=json.loads((base/'results'/f'{task}_fold{fold}_split.json').read_text());tr,va,te=[np.isin(g,spl[s]) for s in ['train','validation','test']];best=-1
   for frac in [.1,.2,.3,.4,.5]:
    X=np.array([feature(f,frac,rule) for f in files]);m=DecisionTreeClassifier(max_depth=2,min_samples_leaf=2,class_weight='balanced',random_state=42).fit(X[tr],y[tr]);score=balanced_accuracy_score(y[va],m.predict(X[va]))
    if score>best:best=score;pred[te]=m.predict(X[te])
  models[rule]=pred.tolist()
 for m,p in models.items():
  cm=confusion_matrix(y,p).tolist();print(task,m,len(files),cm,balanced_accuracy_score(y,p),f1_score(y,p,average='macro'));runs.extend(dict(task=task,model=m,file=f,subject=s,true_PD=int(a),pred_PD=int(b)) for f,s,a,b in zip(files,g,y,p))
with (out/'predictions.csv').open('w',newline='') as f:
 w=csv.DictWriter(f,fieldnames=runs[0]);w.writeheader();w.writerows(runs)
