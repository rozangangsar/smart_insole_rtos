from pathlib import Path
import time,json
src=Path('train_capstone_pressure15.py').read_text()
exec(src[:src.index('scores=np.zeros')])
import joblib
torch.set_num_threads(1)
root=Path('pressure15_capstone_model/comparison')
models={name:joblib.load(root/(name+'_danis.joblib')) for name in ['Random_Forest','XGBoost']}
for m in models.values():m.set_params(n_jobs=1)
cnn=PressureCnn();cnn.load_state_dict(torch.load('pressure15_capstone_model/heldout_danis.pt',map_location='cpu'));cnn.eval()
def feats(a):
 return np.concatenate([a.mean(1),a.std(1),np.percentile(a,5,axis=1),np.percentile(a,95,axis=1),np.sqrt((a*a).mean(1)),np.abs(np.diff(a,axis=1)).mean(1)],axis=1)
res={};rng=np.random.default_rng(42);inputs=[X[i:i+1].numpy().copy()*2000 for i in rng.choice(len(X),330)]
with torch.inference_mode():
 for name in ['CNN',*models]:
  times=[];core=[]
  for i,a in enumerate(inputs):
   t=time.perf_counter_ns();b=(a-a.mean(1,keepdims=True))/2000
   f=torch.from_numpy(b) if name=='CNN' else feats(b)
   u=time.perf_counter_ns()
   if name=='CNN': torch.softmax(cnn(f),1)[0,1].item()
   else:models[name].predict_proba(f)[0,1]
   end=time.perf_counter_ns()
   if i>=30:times.append((end-t)/1e6);core.append((end-u)/1e6)
  res[name]=dict(total_median_ms=np.median(times),total_p95_ms=np.percentile(times,95),model_median_ms=np.median(core))
print(res);(root/'latency_laptop.json').write_text(json.dumps(res,indent=2))
