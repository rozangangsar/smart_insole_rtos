"""Shared training/recording contract for the bilateral pressure-only classifier.

All times in this module are integer nanoseconds. Alignment to the receiver's
clock happens upstream. Here we fill *existing* grid rows only. Source packets
and the unsmoothed stream used for event detection are never rewritten.
"""
from dataclasses import dataclass
import math

import numpy as np

RATE = 50
LENGTH = 100
STRIDE = 25
PERIOD = 20_000_000
CHANNELS = tuple(f"{side}_fsr{i}" for side in ("left", "right") for i in range(1,9)
                 if not (side == "right" and i == 6))
INDEX = tuple(i for i in range(16) if i != 13)
PIPELINE = "pressure-v2"
RMS_FLOOR = 40.0
RMS_GAIN = 0.2
MAX_GAP = 100_000_000
MAX_REPAIRS = 10
MIN_ACTIVE = 2
MIN_SPAN = 40.0
MIN_WINDOWS = 10
MIN_OBSERVED = 500
MIN_COVERAGE = 80
LIMIT_ROWS = 200_000
MESSAGES = {
    'no_bilateral': 'Belum ada data valid dari kedua kaki.',
    'too_short': 'Durasi gerak valid kurang dari 10 detik.',
    'coverage': 'Kurang dari 80% jendela memiliki data lengkap.',
    'no_motion': 'Perubahan pijakan kedua kaki belum cukup.',
    'few_windows': 'Belum terkumpul 10 jendela gerak.',
}

def contract():
    return dict(id=PIPELINE, samplingRateHz=RATE, windowFrames=LENGTH,
                strideFrames=STRIDE, maxGapNs=MAX_GAP, maxRepairs=MAX_REPAIRS,
                minActivePerFoot=MIN_ACTIVE, minSpanCounts=MIN_SPAN,
                minObservedFrames=MIN_OBSERVED, minWindows=MIN_WINDOWS,
                minCoveragePercent=MIN_COVERAGE)

def selected(values):
    x = np.asarray(values, dtype=np.float32)
    if x.ndim != 2 or x.shape[1] != 16:
        raise ValueError("Diperlukan 16 kolom respons per frame")
    return x[:, INDEX]

def normalized(values):
    """Center within each selected channel, then normalize its AC RMS."""
    x = selected(values).astype(np.float64)
    if x.shape != (LENGTH,15) or not np.isfinite(x).all():
        raise ValueError("Jendela CNN tidak valid")
    x -= x.mean(axis=0)
    rms = np.sqrt(np.mean(x*x,axis=0))
    return RMS_GAIN*x/np.maximum(rms,RMS_FLOOR)

def parse_frames(records, masks=None):
    frames = []
    for row in records:
        if len(frames) >= LIMIT_ROWS:
            raise ValueError("Rekaman terlalu panjang")
        t = int(row["host_synchronized_timestamp_ns"])
        if t < 0 or (frames and t <= frames[-1][0]):
            raise ValueError("Timestamp tidak berurutan")
        parts = []
        for side, required in (('left',255), ('right',223)):
            mask = 255 if masks is None else masks.get(
                (side.upper(),row.get(side+'_sequence'),row.get(side+'_device_timestamp_us')),0)
            valid = (row.get(side+'_valid') or '').lower() == 'true' and mask & required == required
            values = []
            if valid:
                for j in range(1,9):
                    try:
                        value = float(row[f'{side}_fsr{j}'])
                    except (KeyError,ValueError,TypeError):
                        value = math.nan
                    if not (0 <= value <= 65535) or not mask & (1 << (j-1)):
                        if side == "right" and j == 6:
                            value = 0.0  # not a CNN or FSM input
                        else:
                            valid = False
                            break
                    values.append(value)
            parts.append(np.asarray(values,dtype=np.float32) if valid else None)
        frames.append((t,*parts))
    return frames

def packet_masks(rows):
    result = {}
    for row in rows:
        value = int(row["sensor_valid_mask"])
        if not 0 <= value <= 255:
            raise ValueError("Mask kanal tidak valid")
        result[(row["side"].upper(),row["sequence"],row["device_timestamp_us"])]=value
    return result

def repair_frames(times, data, valid):
    """No extrapolation, no fabricated rows across a reset or missing timestamps."""
    repaired = np.zeros(len(data),dtype=bool)
    result = data.copy()
    ix = np.flatnonzero(valid)
    for l,r in zip(ix,ix[1:]):
        if r == l+1 or times[r]-times[l] > MAX_GAP:
            continue
        if not np.all(np.diff(times[l:r+1]) == PERIOD):
            continue
        a,b = data[l].astype(float),data[r].astype(float)
        for k in range(l+1,r):
            result[k] = a+(b-a)*((times[k]-times[l])/(times[r]-times[l]))
            repaired[k] = True
    return result, repaired

def motion_check(values):
    """A signal-quality heuristic, not a clinical definition of walking."""
    x = selected(values).astype(float)
    if len(x) != LENGTH or not np.isfinite(x).all():
        return False
    changes=[]
    for foot in (x[:,:8],x[:,8:]):
        v=np.sort(foot,axis=0)
        if int((v[94]-v[4]>=MIN_SPAN).sum()) < MIN_ACTIVE:
            return False
        total=foot.sum(1)
        v=np.sort(total)
        lo,hi=v[4],v[94]
        if hi-lo < MIN_SPAN*foot.shape[1]:
            return False
        level=total[(total<=lo+.35*(hi-lo))|(total>=lo+.65*(hi-lo))] > (lo+hi)/2
        changes.append(int(np.count_nonzero(np.diff(level))))
    return min(changes)>=1 and max(changes)>=2

def quality_status(possible, valid, moving, observed, bilateral):
    if not bilateral:
        return 'no_bilateral'
    if not possible:
        return 'too_short'
    if valid*100 < MIN_COVERAGE*possible:
        return 'coverage'
    if not moving:
        return 'no_motion'
    if moving < MIN_WINDOWS:
        return 'few_windows'
    if observed < MIN_OBSERVED:
        return 'too_short'
    return 'ok'

@dataclass
class Selection:
    values: np.ndarray
    times: np.ndarray
    raw: np.ndarray
    repaired: np.ndarray
    valid_starts: list
    starts: list
    quality: dict

def select_recording(frames,repair=True):
    times=np.asarray([row[0] for row in frames],dtype=np.int64)
    if np.any(times<0) or np.any(np.diff(times)<=0):
        raise ValueError('Timestamp tidak berurutan')
    n=len(frames)
    raw=np.full((n,16),np.nan,dtype=np.float32)
    for k,(_,left,right) in enumerate(frames):
        if left is not None: raw[k,:8]=left
        if right is not None: raw[k,8:]=right
    used=selected(raw)
    valid=np.isfinite(used).all(1)&(used>=0).all(1)&(used<=65535).all(1)
    if repair:
        values,repaired=repair_frames(times,raw,valid)
    else:
        values,repaired=raw,np.zeros(n,dtype=bool)
    clean=valid|repaired
    used_obs=np.zeros(n,dtype=bool)
    covered=[];starts=[]
    discontinuities=np.diff(times)!=PERIOD
    for i in range(0,n-LENGTH+1,STRIDE):
        w=slice(i,i+LENGTH)
        if discontinuities[i:i+LENGTH-1].any() or not clean[w].all() or repaired[w].sum()>MAX_REPAIRS:
            continue
        covered.append(i)
        if motion_check(values[w]):
            starts.append(i)
            used_obs[w]=True
    grid=max(n,1+(int(times[-1])-int(times[0]))//PERIOD) if n else 0
    possible=max(0,1+(grid-LENGTH)//STRIDE)
    observed=int(np.sum(used_obs&valid))
    reason=quality_status(possible,len(covered),len(starts),observed,bool(valid.any()))
    metrics=dict(frames=n,bilateralFrames=int(valid.sum()),repairedFrames=int(repaired.sum()),
                 discontinuities=int(discontinuities.sum()),possibleWindows=possible,validWindows=len(covered),
                 motionWindows=len(starts),excludedQuiet=len(covered)-len(starts),
                 observedMotionFrames=observed,observedMotionSeconds=observed/RATE,
                 coveragePercent=100*len(covered)/possible if possible else 0.,
                 reason=reason,accepted=reason=='ok')
    return Selection(values,times,raw,repaired,covered,starts,metrics)
