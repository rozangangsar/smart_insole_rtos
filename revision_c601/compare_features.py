"""Matched-window, matched-participant controls. No changes to historic C601 results."""
from study import data, windows, evaluate
from data import ARCHIVE, DEFAULT_RESULTS, FOLDS, save
from sklearn.ensemble import RandomForestClassifier
from xgboost import XGBClassifier
import numpy as np
import json, csv
from pathlib import Path
def tabulate(root):
    scores=[]; metrics=[]
    for f in sorted((root/'runs').glob('*.json')):
        obj=json.loads(f.read_text())
        for v in obj['sessions']:
            scores.append(dict(model=obj['variant'],repeat=obj['repeat'],**v))
        metrics.append(dict(model=obj['variant'],repeat=obj['repeat'],windows=obj['window']['n'],**obj['session']))
    return scores,metrics

if __name__=='__main__':
    folder=DEFAULT_RESULTS
    scores,metrics=tabulate(folder)
    ds,_=data(ARCHIVE)
    xt,ids,g,y,starts=windows(ds,True,True,'rms')
    x=xt.numpy()
    reference=list(csv.DictReader((folder/'oof/rms.csv').open(encoding='utf-8-sig')))
    assert [(int(r['session']),int(r['frame_start'])) for r in reference]==list(zip(ids,starts))
    features=np.concatenate([x.mean(1),x.std(1),np.percentile(x,5,axis=1),np.percentile(x,95,axis=1),
                             np.sqrt((x*x).mean(1)),np.abs(np.diff(x,axis=1)).mean(1)],axis=1)
    assert features.shape==(len(y),90) and np.isfinite(features).all()
    for rep in range(10):
        for algo in ['RF','XGBoost']:
            p=np.full(len(y),np.nan)
            for fold,who in enumerate(FOLDS):
                train=np.flatnonzero(g!=who);test=np.flatnonzero(g==who)
                assert set(g[train]).isdisjoint(g[test])
                counts={v:int(sum(g[train]==v)) for v in set(g[train])}
                w=np.array([1/counts[g[i]] for i in train])
                for c in (0,1):
                    w[y[train]==c]/=w[y[train]==c].sum()
                w/=w.mean()
                seed=42+fold+rep*10
                if algo=='RF':
                    model=RandomForestClassifier(n_estimators=300,max_depth=8,min_samples_leaf=3,random_state=seed,n_jobs=2)
                else:
                    model=XGBClassifier(n_estimators=200,max_depth=3,learning_rate=.03,min_child_weight=5,reg_lambda=10,subsample=.8,colsample_bytree=.8,n_jobs=2,random_state=seed,tree_method='hist')
                model.fit(features[train],y[train],sample_weight=w)
                p[test]=model.predict_proba(features[test])[:,1]
            assert np.isfinite(p).all()
            result=[]
            for sid in np.unique(ids):
                k=ids==sid
                result.append(dict(model=algo,repeat=rep,session=int(sid),participant=g[k][0],label=int(y[k][0]),score=float(p[k].mean()),n=int(k.sum())))
            m=evaluate(np.array([r['label']for r in result]),np.array([r['score']for r in result]))
            metrics.append(dict(model=algo,repeat=rep,windows=len(y),**m))
            scores.extend(result)
            print(rep,algo,m['correct'],m['fp'],m['fn'],flush=True)
    save(folder/'all_sessions.csv',scores);save(folder/'all_metrics.csv',metrics)
    for variant in sorted(set(r['model']for r in metrics)):
        sub=[r for r in metrics if r['model']==variant]
        print(variant,len(sub),[round(np.mean([r[k]for r in sub]),4) for k in ['accuracy','recall','specificity','macroF1']])
