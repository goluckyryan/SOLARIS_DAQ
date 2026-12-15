# Open issues

Known problems and unverified behaviour in the current code. When an item is fixed, delete it.
Scalar-specific gaps are listed in `scalar.md` (*Known gaps*).

Each item below was re-checked against **this branch's** code, not copied. Two kinds of item have
been deleted because they do not describe this tree: master's "`Histogram1D` half a bin is not drawn
at each end" (this branch's `Histogram1D` builds two vertices per bin edge and spans `[xMin, xMax]`
exactly — see *Histogram drawing differs* below), and master's "`UpdateStatus()` is a blocking read"
gap (the status-only path reads the cached snapshot here).

---

## New/Change/Reload Exp

The flow is described in [experiment-workflow.md](experiment-workflow.md). Found by reading the
code; none of these has been reproduced. All of them were verified to be **present in this branch's
`mainwindow.cpp`**, and the code is the same as master's in each case.

- **Git can run in the wrong repository.** With `analysisPath` empty, every git call runs in the
  folder the DAQ was started from — usually the DAQ's own source repository — and Create would
  branch, `git add -A`, commit and push there. `CloseDigitizers` turns `bnNewExp` on without checking
  `analysisPath`. A plain folder inside another repository has the same problem: git uses the outer one.
- **Git results are not checked.** Create switches `expName`, the folders and `expName.sh` before
  `git checkout -b`; Change logs "Switched" without knowing whether `git checkout` worked. When git
  refuses (the branch already exists, a lock file left behind), the result is an experiment with
  folders and no branch, and the "initial commit" lands on the previous branch. Every call is
  `git.start(...)` + `waitForFinished()` with no exit-code check.
- **Change does not check the branch name.** Change keeps only the part after the last `/` of the
  chosen entry, so a branch named `a/b` is switched to as `b`. Names typed in the DAQ are validated,
  but a branch made elsewhere is not.
  ⚠ **This branch is worse than master here**: master added a `CheckExpName()` gate on both the typed
  name and the created name (`^[A-Za-z0-9._-]+$`, length, `..`, trailing `.`, `HEAD`). This branch
  has **no such function**. The only check here is `CreateNewExperiment()` refusing the literal
  `HEAD`/`head`; nothing restricts the characters, and `expName` goes straight into `rawDataPath`,
  `rootDataPath`, `expName.sh` and the elog name. A name containing `/` therefore makes nested
  data folders (`expDataPath = masterExpDataPath + "/" + expName`), and one containing `..`
  escapes the intended parent — including out of `/mnt/data1/`, which is built the same way
  (`rootDataPath = "/mnt/data1/" + expName + "/"`) on the shared-path branch. A leading `/` is
  not an escape: it just yields a doubled separator.
  Porting master's gate is a separate item, not part of this document.
- **A remote-only experiment typed by name** (`X`, listed as `remotes/origin/X`) is not matched, so
  Create makes a new branch `X` from the current branch; the push is then refused, silently.
- **The branch list hides by substring:** the combo skips any entry for which
  `existGitBranches[i].contains(presentBranch)` is true, so on branch `exp`, `exp2` and `old_exp` are
  not offered. A branch that exists locally and on the remote is listed twice (`remotes/origin/X` and
  `X` are separate lines of `git branch -a`).
- **More than one git remote:** the names are joined into one (`originupstream`), the push fails, and
  the log says "Pushed".
- **A repository with no commits yet** looks like "no repository" (`git branch -a` output is empty),
  so Create runs `git init -b` again; git ignores `-b` there and the first commit goes to the
  repository's original branch.
- **Disk space** in the dialog is the root file system's, not the data disk's
  (`QStorageInfo::root()`, `mainwindow.cpp:2328`). Note this is *separate* from the 10 GB save guard,
  which does resolve the data path's own volume — the dialog just does not use it.

---

## Scalar: 16+ boards can overflow the paint stack

`SetUpScalar()` parents every line edit and label directly to the scalar widget, one flat
`QGridLayout`. Qt paints siblings with one recursion level per sibling
(`QWidgetPrivate::paintSiblingsRecursive`), so ~128 line edits per board plus labels means 16 or more
boards overflow the default 8 MB stack and segfault on the first paint. Master fixed it by giving
each column its own container widget. **Not adopted, and not reproduced** — this bench has one board,
so there is no crash log here, only the upstream fix and the mechanism. See `scalar.md`
(*Window layout*) for what adopting it involves.

---

## Not yet checked on hardware

These behaviours build and the GUI launches, but nobody has confirmed them on a board **on this
branch**. Items master listed here that this branch has since measured are deleted: the file-write
warning (reproduced live, growing count, warning reaching a subscribed broker client) and the
"next run starts clean at `_000`" half of it (`outFileIndex = 0` in `OpenOutFile`).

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

Two of these are weaker here than on master, because of how this branch reaches the board:

- In **broker mode** the settings panel reads through the broker's cache, so "the combo must read back
  what was written" tests the cache as much as the board. Check it in standalone too, or check it
  against a `set` + explicit read-back over the CLI.
- The **`_000` / file-warning** check has to be done against a broker that is writing the file, not
  the GUI: in broker mode the GUI's `Digitizer2Gen` is a placeholder and cannot fail an open.

---

## Broker-mode-only issues, not present upstream

Listed here so this file stays the one place to look.

- **Accepted rate in broker mode is the broker's number, not the client's.** It is correct for
  "hits the PC received", but it is computed in another process and cannot be attributed to a
  particular client. See `scalar.md`.
- **A client-side histogram saturates at 10 kHz/channel** — `PublishHitSummaries` batches at most
  1000 hits per channel per publish. Not a defect, a routing limit; it becomes one if someone reads a
  flat 10 kHz as "the rate ceiling".
- **`trace` disables all 64 channels** (`ChEnable False` on `/ch/0..63/`) and its restore silently did
  not take. It also forces `WaveTriggerSource=ChSelfTrigger`, so it cannot capture a channel driven by
  an external trigger. After any `trace`, re-read `ChEnable` on every channel you care about.

---

## Histogram drawing differs from master

Not an open issue — a warning to whoever ports between the two. Master's `Histogram1D` puts **one
vertex per bin at the bin centre** (`xMin + (i + 0.5)*dX`) and draws with `QCPGraph::lsStepCenter`;
this branch puts **two vertices per bin edge** (`xMin + i*dX`, repeated) and draws the default line
style. The two are not interchangeable: master's leaves a half-bin blank at each end (its own open
issue), this branch's spans the full range but draws steps differently. A port that copies one file
over the other changes the plot's appearance without changing any number.
