"""Verify the released tables without retraining or reading raw recordings."""
from collections import Counter, defaultdict
import csv
from pathlib import Path
import json
from hashlib import sha256
from statistics import mean
from math import isclose

HERE = Path(__file__).resolve().parent
ROOT = HERE / "results"


def rows(name):
    with (ROOT / (name + ".csv")).open(encoding="utf-8-sig", newline="") as f:
        return list(csv.DictReader(f))


def check(ok, what):
    if not ok:
        raise ValueError("Mismatch: " + str(what))


def digest(p):
    return sha256(p.read_bytes()).hexdigest()


def main():
    params = json.loads((ROOT/"run.json").read_text())
    check(digest(HERE/"study.py")==params["runtime_sha256"], "study.py")
    check(digest(HERE/"pressure_pipeline.py")==params["pipeline_sha256"], "pressure_pipeline.py")
    model = ROOT / "deployment" / "pressure15.json"
    meta = json.loads(model.read_text())
    check(meta["sourceSha256"]==params["source"], "dataset fingerprint")
    check(meta["qualityGate"]==params["parameters"], "gates")
    check(meta["trainingWindowCount"]==1007 and meta["trainingSessionCount"]==14, "training size")
    check(len(meta["channelNames"])==15 and "right_fsr6" not in meta["channelNames"], "channel selection")
    quality = rows("quality")
    check(len(quality)==14 and all(r["accepted"]=="True" for r in quality), "accepted")
    names = {int(r["session"]):r["participant"] for r in quality}
    labels = {int(r["session"]):int(r["label"]) for r in quality}
    check(Counter(names.values())==dict(A=5,B=4,C=4,D=1), "participants")
    check(sum(labels.values())==6, "label distribution")
    for k,v in dict(possibleWindows=1095,strict=1043,validWindows=1063,
                    motionWindows=1007,repairedFrames=21,excludedQuiet=56).items():
        check(sum(int(i[k]) for i in quality)==v,k)
    for subject in "ABCD":
        obj = json.loads((ROOT / "folds" / ("test_"+subject+".json")).read_text())
        check(obj["trainingParticipantCount"]==3 and obj["trainingSessionCount"]==14-list(names.values()).count(subject),subject)
        check(obj["trainingWindowCount"]==sum(int(r["motionWindows"])for r in quality if r["participant"]!=subject),subject)
    records=defaultdict(list)
    for r in rows("all_sessions"):
        sid=int(r["session"])
        check(names[sid]==r["participant"] and labels[sid]==int(r["label"]),sid)
        records[r["model"],int(r["repeat"])].append(r)
    metrics=rows("all_metrics")
    check(len(records)==len(metrics)==120, "number of runs")
    for r in metrics:
        key=r["model"],int(r["repeat"])
        chunk=records[key]
        check(len(chunk)==len({i["session"]for i in chunk})==int(r["n"]),key)
        check(sum(int(i["n"]) for i in chunk)==int(r["windows"]),key)
        ct=Counter((int(i["label"]), int(float(i["score"])>=.5))for i in chunk)
        tn,fp,fn,tp=(ct[0,0],ct[0,1],ct[1,0],ct[1,1])
        rec=tp/(tp+fn); spec=tn/(tn+fp)
        for k,v in dict(tn=tn,fp=fp,fn=fn,tp=tp,correct=tn+tp,
                        accuracy=(tn+tp)/len(chunk),recall=rec,specificity=spec,
                        balanced=(rec+spec)/2,macroF1=tp/(2*tp+fp+fn)+tn/(2*tn+fp+fn)).items():
            check(isclose(float(r[k]),v,abs_tol=1e-10),(key,k))
    for v in ["fixed_strict_all","rms_strict_all","rms_repair_all","rms_strict_motion",
              "fixed","z_score","minmax","robust","z_scaled","RF","XGBoost","rms"]:
        rr=[r for r in metrics if r["model"]==v]
        check(len(rr)==10,v)
        print(f"{v:19} n={int(rr[0]['n']):2}  {mean(float(r['accuracy'])for r in rr):.1%}")
    misses=Counter(int(x["session"]) for rep in range(10) for x in records["rms",rep]
                   if (float(x['score'])>=.5)!=bool(int(x['label'])))
    check(misses=={14:7,12:1},misses)
    ref=rows("oof/rms")
    check(len(ref)==1007,"OOF")
    for x in records["rms",0]:
        vals=[float(r["abnormal_probability"])for r in ref if r["session"]==x["session"]]
        check(isclose(mean(vals),float(x["score"]),abs_tol=1e-6),x["session"])
    f0=[r for r in rows("fsm_original")if names[int(r["session"])]=="A"]
    check((sum(int(r["intervals"])for r in f0),sum(int(r["strict"])for r in f0))==(63,6),"historic FSM")
    f=rows("fsm_revision")
    for k,v in dict(initialContacts=697,candidateCycles=636,referenceCycles=112,
                    rejectedIntervals=26,heelContacts=270,flatContacts=394,frontContacts=33).items():
        check(sum(int(r[k])for r in f)==v,k)
    check(len(rows("fsm_events"))==2336 and len(rows("fsm_cycles"))==636,"event count")
    parity=rows("parity")
    check(len(parity)==14 and all(r["weights_sha256"]==digest(model) and r["android"]==r["desktop"] for r in parity),"Android and PC")
    check(sum(int(x["windows"])for x in parity)==1007 and sum(int(x["fsm_events"])for x in parity)==2336,"parity rows")
    check(max(float(x["maxWindowError"])for x in parity)<1.51e-15,"window parity")
    check(max(float(x["sessionError"])for x in parity)<2.23e-16,"session parity")
    print("Verified: 14 sessions, 10 repetitions, 1,007 windows, 2,336 events; model", digest(model))


if __name__=="__main__":
    main()
