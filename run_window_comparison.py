from pathlib import Path
import subprocess,json
source=Path('train_capstone_pressure15.py').read_text()
root=Path('pressure15_capstone_model/window_comparison');root.mkdir(exist_ok=True)
for seconds in [.5,1,3,5,10]:
 length=int(seconds*50);target=root/str(seconds)
 code=source.replace("Path('pressure15_capstone_model')",f"Path({str(target)!r})").replace('len(rows)-99','len(rows)-'+str(length-1)).replace('i:i+100',f'i:i+{length}').replace('(100,15)',f'({length},15)').replace('inputLength=100',f'inputLength={length}')
 script=root/f'train_{seconds}.py';script.write_text(code)
 with (root/f'run_{seconds}.log').open('w') as log:
  subprocess.run([r'C:\Users\ROZAN\source\repos\CAPSTONE-BRIN\.venv\Scripts\python.exe',str(script)],stdout=log,stderr=subprocess.STDOUT,check=True)
 report=json.loads((target/'report.json').read_text());print(seconds,report['windows'],report['windowEvaluation'],report['sessionEvaluation'],flush=True)
