# Open issues

Known problems and unverified behaviour in the current code. When an item is fixed, delete it.
Scalar-specific gaps are listed in `scalar.md` (*Known gaps*).

---

## `Histogram1D`: half a bin is not drawn at each end

Each bin is one vertex at its centre, drawn with `QCPGraph::lsStepCenter`. The polyline starts at
`xMin + 0.5*dX` and ends at `xMax - 0.5*dX`, but the x axis range is `[xMin, xMax]`. So the outer
half of the first and last bins is blank. The counts are correct and the tooltip shows them.

At 1000 bins the gap is 0.05% of the width. On a 20-bin histogram it is 2.5% at each end, and the
end bars look clipped.

Possible fix: widen the axis by half a bin on each side, wherever the range is set:

```cpp
xAxis->setRangeLower(xMin - 0.5*dX);
xAxis->setRangeUpper(xMax + 0.5*dX);
```

Adding phantom vertices outside the range would instead need an index offset in every accessor.

---

## New/Change/Reload Exp

The flow is described in [experiment-workflow.md](experiment-workflow.md#the-newchangereload-exp-dialog).
Found by reading the code; none of these has been reproduced yet.

- **Git can run in the wrong repository.** With `analysisPath` empty, every git call runs in the
  folder the DAQ was started from — usually the DAQ's own source repository — and Create would
  branch, `git add -A`, commit and push there. `CloseDigitizers` (`mainwindow.cpp:1139`) turns the
  button on without checking `analysisPath`. A plain folder inside another repository has the same
  problem: git uses the outer one.
- **Git results are not checked.** Create switches `expName`, the folders and `expName.sh` before
  `git checkout -b`; Change logs "Switched" without knowing whether `git checkout` worked. When git
  refuses (the branch already exists, a lock file left behind), the result is an experiment with
  folders and no branch, and the "initial commit" lands on the previous branch.
- **Change does not check the branch name.** Change keeps only the part after the last `/` of the
  chosen entry, so a branch named `a/b` is switched to as `b`. Names typed in the DAQ pass
  `CheckExpName()`, but a branch made elsewhere does not.
- **A remote-only experiment typed by name** (`X`, listed as `remotes/origin/X`) is not matched, so
  Create makes a new branch `X` from the current branch; the push is then refused, silently.
- **The branch list hides by substring:** on branch `exp`, `exp2` and `old_exp` are not offered. A
  branch that exists locally and on the remote is listed twice.
- **More than one git remote:** the names are joined into one (`originupstream`), the push fails,
  and the log says "Pushed".
- **A repository with no commits yet** looks like "no repository", so Create runs `git init -b`
  again; git ignores `-b` there and the first commit goes to the repository's original branch.
- **Disk space** in the dialog is the root file system's, not the data disk's.

---

## Not yet checked on hardware

These behaviours build and the GUI launches, but nobody has confirmed them on a board.

Without hardware (dummy digitizers, GUI launched as `env -i HOME=$HOME DISPLAY=$DISPLAY ./SOLARIS_DAQ`):
- the dummy/disconnected paths in the SOLARIS panel and the settings panel, including setting a
  coincidence time while `coinTime` is empty (reachable only with no hardware).

On a live board:

| Area | Check |
|---|---|
| SOLARIS panel trigger mode | Cycle all five trigger modes; the combo must read back what was written. Include a single-channel detector group. |
| SOLARIS panel Refresh | Change a threshold in the digitizer settings panel, press "Refresh Settings" on the SOLARIS panel; the new value must appear (`RefreshSettings()` re-reads every connected board). |
| Coincidence time with a dummy | One dummy board ahead of a real one, set a coincidence time; the real board must take it. |
| Channel status lamps | Disable one channel; only that channel's lamp row may change. |
| VGA tab | On a non-VX2745 board, `bdVGA` must stay disabled across an ACQ stop/start. Check the tabs for anything else deliberately disabled. |
| Inquiry / Copy tab | Two boards, ACQ started on one only; the Inquiry/Copy box must be disabled. |
| File-write warning | Point a run at a small data path (e.g. a tmpfs) and fill it. The red warning must appear and repeat about every 10 s with a growing count, with ACQ still On. The next run must start clean, with its first file numbered `_000`. |
