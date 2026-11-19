from pathlib import Path
import zipfile, csv, io,json,sys,tempfile
sys.path.insert(0,r'C:\Users\ROZAN\source\repos\CAPSTONE-Komputer')
from postprocess import analyze_recording
from cnn import GaitModel
import numpy as np
reference=list(csv.DictReader(open('pressure15_capstone_model/oof_predictions.csv')))
report=json.loads(Path('pressure15_capstone_model/report.json').read_text())
with zipfile.ZipFile(r'C:\Users\ROZAN\Downloads\Dataset smartinsole_capstone.zip') as z,tempfile.TemporaryDirectory() as tmp:
 for i in [i for i,s in enumerate(report['sessions']) if s['subject']=='rozan']:
  inner=zipfile.ZipFile(io.BytesIO(z.read(report['sessions'][i]['file'])));d=Path(tmp)
  for name in inner.namelist():
   if Path(name).name in ['metadata.json','received_packets.csv','synchronized_frames.csv']:(d/Path(name).name).write_bytes(inner.read(name))
  result=analyze_recording(d); actual=np.array([x['abnormal_probability'] for x in result['timeline']]);expected=np.array([float(r['abnormal_probability']) for r in reference if int(r['session_index'])==i]);print(result['model_version'],len(actual),len(expected),np.max(np.abs(actual-expected)) if len(actual)==len(expected) else None,result['findings'])
 
