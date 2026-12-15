"""Replay bilateral data, with per-foot handling of missing data. No new clinical labels."""
from data import *
from pressure_fsm import PressureFsm

if __name__=='__main__':
    detail=[];events=[];intervals=[]
    for sn,g,label,frames in read_sessions():
        for j in [0,1]:
            side=('LEFT','RIGHT')[j]
            fsm=PressureFsm(j==1)
            for r in frames:
                fsm.update_ns(r[0],r[1+j])
            m=fsm.metrics();m.pop('events')
            detail.append(dict(session=sn,group=g,label=label,foot=side,**m))
            events.extend(dict(session=sn,foot=side,event=e,time_s=(ts-frames[0][0])/1e9) for ts,e in fsm.events)
            intervals.extend(dict(session=sn,foot=side,start_s=(a-frames[0][0])/1e9,end_s=(b-frames[0][0])/1e9,
                                  duration_s=(b-a)/1e9,reference=full)for a,b,full in fsm.intervals)
    save(DEFAULT_RESULTS/'fsm_revision.csv',detail)
    save(DEFAULT_RESULTS/'fsm_events.csv',events)
    save(DEFAULT_RESULTS/'fsm_cycles.csv',intervals)
    for group in 'ABCD*':
        a=[d for d in detail if d['group']==group or group=='*']
        print(group,'onsets heel flat front cycles strict skip reject',*(sum(d[k] for d in a) for k in ('initialContacts','heelContacts','flatContacts','frontContacts','candidateCycles','referenceCycles','skippedFlat','rejectedIntervals')))
