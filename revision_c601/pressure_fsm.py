"""Per-foot contact events on observed (never gap-filled) pressure frames.

Match Android's AdaptivePressureGait. A first contact can be heel, flat, or
forefoot. Only the exact heel-to-heel event sequence is marked complete.
"""
from collections import Counter, deque
from statistics import median
import math

FSM_VERSION = "pressure-contact-v2"
LANDINGS = ("HES", "IC_FLAT", "IC_FRONT")
REFERENCE = ("HES", "FOF", "HER", "TOF", "HES")


class PressureFsm:
    def __init__(self, right):
        self.right = right
        self.history = deque(maxlen=200)
        self.counts = Counter()
        self.intervals = []
        self.rejected = 0
        self.events = []
        self.reset()

    def reset(self):
        self.history.clear()
        self.count = 0
        self.last = self.last_event = self.first = self.start = None
        self.filtered = None
        self.active = [False] * 8
        self.state = self.last_contact = self.candidate = 'AIR'
        self.ready = False
        self.stable = 0
        self.sequence = []

    def _update_limits(self):
        self.on, self.off = [], []
        # A single drifting electrode should not keep the foot in contact.
        # Use this proxy only if the whole-foot span is measurable.
        total = sorted(sum(v) - (v[5] if self.right else 0.) for v in self.history)
        self.low = total[int((len(total)-1)*.05)]
        self.span = total[int((len(total)-1)*.95)] - self.low
        for v in zip(*self.history):
            ordered = sorted(v)
            low = ordered[int((len(v)-1)*.05)]
            span = ordered[int((len(v)-1)*.95)] - low
            self.on.append(low + max(40., .20*span) if span >= 40 else math.inf)
            self.off.append(low + max(20., .10*span) if span >= 40 else math.inf)

    def _observe(self, values):
        if self.filtered is None:
            self.filtered = values
        else:
            self.filtered = [old+.35*(v-old) for old,v in zip(self.filtered,values)]
        self.active = [v > (self.off[i] if self.active[i] else self.on[i])
                       for i,v in enumerate(self.filtered)]
        total = sum(self.filtered) - (self.filtered[5] if self.right else 0.)
        dynamic = self.span >= (7 if self.right else 8)*40
        if dynamic and total <= self.low + .10*self.span:
            return 'AIR'
        heel = self.active[0]
        front = [self.active[i] for i in ((2,4) if self.right else (2,4,5))]
        if heel:
            return 'FOOT_FLAT' if all(front) else 'HEEL_ONLY'
        if all(front):
            return 'FOREFOOT_ONLY'
        return 'OTHER_CONTACT' if any(front) or (dynamic and total>self.low+.20*self.span) else 'AIR'

    def _transition(self, current):
        previous = self.last_contact
        if current == 'OTHER_CONTACT':
            return None
        if current == 'AIR':
            self.ready = True
        if previous == 'AIR' and self.ready:
            return {'HEEL_ONLY':'HES','FOOT_FLAT':'IC_FLAT',
                    'FOREFOOT_ONLY':'IC_FRONT'}.get(current)
        if previous == 'HEEL_ONLY' and current == 'FOOT_FLAT':
            return 'FOF'
        if previous == 'FOOT_FLAT' and current == 'FOREFOOT_ONLY':
            return 'HER'
        if previous == 'HEEL_ONLY' and current == 'FOREFOOT_ONLY':
            return 'HER_WITHOUT_FOF'
        if current == 'AIR':
            return {'FOREFOOT_ONLY':'TOF','FOOT_FLAT':'TOF_WITHOUT_PUSH_OFF',
                    'HEEL_ONLY':'CONTACT_END'}.get(previous)
        if previous == 'FOOT_FLAT' and current == 'HEEL_ONLY':
            return 'STANCE_SHIFT_BACK'
        if previous == 'FOREFOOT_ONLY' and current in ('FOOT_FLAT','HEEL_ONLY'):
            return 'HEEL_RETURN'
        return None

    def update(self, t, values):
        """Timestamp in microseconds. A missing foot clears only its own segment."""
        return self.update_ns(round(t*1000),values)

    def update_ns(self, t, values):
        t = int(t)
        if values is None or len(values)!=8 or not all(math.isfinite(x) for x in values):
            self.reset()
            return None
        if self.last is not None and not 0 < t-self.last <= 50_000_000:
            self.reset()
        self.last = t
        values = [float(v) for v in values]
        self.history.append(values)
        self.count += 1
        if self.count < 50:
            return None
        if self.count % 25 == 0:
            self._update_limits()
        observed = self._observe(values)
        if observed != self.candidate or not self.stable:
            self.candidate, self.first, self.stable = observed,t,1
            return None
        self.stable += 1
        if self.stable < 3 or t-self.first < 30_000_000:
            return None
        if observed == self.state:
            if observed == 'AIR':
                self.ready = True
            return None
        event = self._transition(observed)
        if event and self.last_event is not None and t-self.last_event < 50_000_000:
            return None
        self.state = observed
        if observed != 'OTHER_CONTACT':
            self.last_contact = observed
        if not event:
            return None
        self.last_event = t
        self.counts[event] += 1
        self.events.append((t,event))
        if self.start is not None:
            self.sequence.append(event)
        if event in LANDINGS:
            if self.start is not None:
                dt = t-self.start
                if 400_000_000 <= dt <= 4_000_000_000:
                    self.intervals.append((self.start,t,tuple(self.sequence)==REFERENCE))
                else:
                    self.rejected += 1
            self.start = t
            self.sequence = [event]
        return event

    @property
    def cycles(self):
        return len(self.intervals)

    @property
    def strikes(self):
        return self.counts['HES']

    def metrics(self):
        return dict(initialContacts=sum(self.counts[k] for k in LANDINGS),
                    heelContacts=self.strikes,flatContacts=self.counts['IC_FLAT'],
                    frontContacts=self.counts['IC_FRONT'],candidateCycles=self.cycles,
                    referenceCycles=sum(x[2] for x in self.intervals),
                    skippedFlat=self.counts['HER_WITHOUT_FOF'],
                    rejectedIntervals=self.rejected,
                    medianCycleMs=median([(b-a)/1e6 for a,b,_ in self.intervals]) if self.cycles else None,
                    events=dict(self.counts))

    def summary(self):
        return describe_foot('Kanan' if self.right else 'Kiri',self.metrics())


def describe_foot(name, m):
    text = (f"{name}: {m['candidateCycles']} kandidat siklus, {m['referenceCycles']} urutan lengkap. "
            f"Kontak awal: {m['heelContacts']} tumit, {m['flatContacts']} datar, "
            f"{m['frontContacts']} depan.")
    if m['medianCycleMs'] is not None:
        text += f" Median siklus {m['medianCycleMs']:.0f} ms."
    if m['skippedFlat']:
        text += f" {m['skippedFlat']} transisi tumit ke depan tanpa fase datar terdeteksi."
    if m['rejectedIntervals']:
        text += f" {m['rejectedIntervals']} interval di luar 0,4–4 detik."
    return text


def bilateral_metrics(feet):
    left, right = (foot.metrics() for foot in feet)
    result = dict(version=FSM_VERSION,left=left,right=right)
    a,b = left['medianCycleMs'],right['medianCycleMs']
    result['cycleAsymmetryPct'] = (200*abs(a-b)/(a+b) if a and b and
        min(left['candidateCycles'],right['candidateCycles']) >= 3 else None)
    return result
