"""Run the D-07 C601 scripts with one archive and an isolated output directory."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys

ROOT = Path(__file__).resolve().parent


def invoke(component, archive, out):
    # The original scripts import data.ARCHIVE and data.DEFAULT_RESULTS.
    # Keep the training script identical to the version recorded in run.json.
    import data
    data.ARCHIVE = archive
    data.DEFAULT_RESULTS = out
    if component == "quality":
        # data.py binds its own defaults if run as __main__. Use its loader here.
        from pressure_pipeline import select_recording
        rows = []
        for sn, who, y, frames in data.read_sessions(archive):
            strict = select_recording(frames, repair=False)
            selected = select_recording(frames)
            rows.append(dict(session=sn, participant=who, label=y,
                             strict=len(strict.valid_starts), strictMotion=len(strict.starts),
                             **selected.quality))
        data.save(out / "quality.csv", rows)
    elif component == "fsm":
        # Override the default path for the imported loader only in this process.
        read = data.read_sessions
        data.read_sessions = lambda: read(archive)
        runpy.run_path(str(ROOT / "evaluate_fsm.py"), run_name="__main__")
    elif component == "models":
        runpy.run_path(str(ROOT / "compare_features.py"), run_name="__main__")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--archive", type=Path, required=True)
    cli.add_argument("--out", type=Path, required=True)
    cli.add_argument("--component", choices=["all", "quality", "fsm", "models"], default="all")
    args = cli.parse_args()
    archive, out = args.archive.resolve(), args.out.resolve()
    if out == ROOT/"results" or (ROOT/"results") in out.parents:
        cli.error("Use a new folder, separate from the archived results.")
    if not archive.is_file():
        cli.error("Please supply Dataset smartinsole_capstone.zip")
    reference = json.loads((ROOT / "results" / "run.json").read_text(encoding="utf-8"))
    if hashlib.sha256(archive.read_bytes()).hexdigest() != reference["source"]:
        cli.error("This script reproduces the 14-session archive in results/run.json only.")
    if args.component != "all":
        out.mkdir(parents=True, exist_ok=True)
        invoke(args.component, archive, out)
        return
    if out.exists() and any(out.iterdir()):
        cli.error("Use a new or empty output directory.")
    out.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.update(OMP_NUM_THREADS="2", MKL_NUM_THREADS="2", OPENBLAS_NUM_THREADS="1")
    base = ["--archive", str(archive), "--out", str(out)]
    for program, options in [
        ("reproduce.py", ["--component", "quality"]),
        ("reproduce.py", ["--component", "fsm"]),
        ("study.py", ["--folds", "10", "--threads", "2"]),
        ("reproduce.py", ["--component", "models"]),
        ("study.py", ["--export", "--threads", "2"]),
    ]:
        subprocess.run([sys.executable, str(ROOT / program), *base, *options],
                       env=env, check=True, cwd=ROOT)
    print("New results:", out)


if __name__ == "__main__":
    main()
