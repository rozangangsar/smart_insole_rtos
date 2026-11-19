from pathlib import Path
import subprocess,sys
s=Path('train_capstone_pressure15.py').read_text()
root=Path('cnn_channel_comparison');root.mkdir(exist_ok=True)
for name,ids in [('four_per_foot',[1,3,5,6]),('all_eight',list(range(1,9))),('previous15_matched',None)]:
 c=s.replace("Path('pressure15_capstone_model')",f"Path('cnn_channel_comparison/{name}')").replace("('right',223)","('right',255)")
 if ids:
  c=c.replace("range(1,9) if not(side=='right' and i==6)",repr(ids)).replace('100,15','100,'+str(len(ids)*2)).replace('Conv1d(15,8,5)',f'Conv1d({len(ids)*2},8,5)').replace("excludedChannels=['right_fsr6']","excludedChannels=[f'{side}_fsr{i}' for side in ('left','right') for i in range(1,9) if f'{side}_fsr{i}' not in channels]")
 c=c.replace('capstone-pressure15-from-scratch-v1','capstone-'+name+'-v1')
 p=root/(name+'.py');p.write_text(c)
 with (root/(name+'.log')).open('w') as f:subprocess.run([sys.executable,str(p)],stdout=f,stderr=subprocess.STDOUT,check=True)
 print(name,'complete',flush=True)
