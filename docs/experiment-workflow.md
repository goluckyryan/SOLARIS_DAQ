# Experiment setup: settings file, changing experiment, and the analysis folder

How the DAQ knows which experiment it is running, where that experiment's data go, and what it
shares with the analysis folder. Getting any of it wrong costs a run.

---

## 1. `programSettings.txt` is a positional file

Not JSON, not INI, not `QSettings` — **fifteen bare lines, identified by position**, terminated by a
line starting with `//----`. Read by `MainWindow::LoadProgramSettings()` (`mainwindow.cpp:1961`)
through a `switch` on the line index, written back in the same order by `SaveProgramSettings()`
(`mainwindow.cpp:2123`).

| line | field | notes |
|---|---|---|
| 0 | masterExpDataPath | root of all raw data |
| 1 | isSaveSubFolder | the literal string `SubFolder` or anything else |
| 2 | expName | the experiment name — see section 2 |
| 3 | IPListStr | comma-separated digitizer IPs |
| 4 | analysisPath | the analysis working folder |
| 5 | DatabaseIP | InfluxDB |
| 6 | DatabaseName | |
| 7 | DatabaseToken | |
| 8 | ElogIP | |
| 9 | ElogUser | |
| 10 | ElogPWD | |
| 11 | ElogPort | |
| 12 | ElogUseSSL | the literal string `SSL` |
| 13 | ElogName | |
| 14 | ElogNameSameAsExp | the literal string `SameAsExp` |

Read from `QDir::current()`, written to `programPath` — normally the same place, but not
necessarily if the DAQ is launched from elsewhere.

### The rules that keep it working

**Order is frozen. New fields go on the end, never in the middle.** The comments at
`mainwindow.cpp:2012` and `:2014` say so, and `:2023` back-fills
(`if(count <= 12) ElogUseSSL = (ElogPort == "443")`) so that a shorter, older file still loads. Insert
a line and every field after it silently shifts to the wrong variable — the file will load without
complaint and your elog password becomes your database token.

**Blank lines are meaningful.** An unset field is an empty line, not an absent one; a typical file
has several blank lines in the middle. Do not tidy them away. (`programSettings.txt` is git-ignored:
each machine has its own.)

**Editing by hand is possible but unforgiving.** There is no validation and no error on a short or
mis-ordered file.

To add a setting you must touch four places: a `case` in `LoadProgramSettings`, a `file.write` in
`SaveProgramSettings` in the matching position, a widget in `ProgramSettingsPanel()`
(`mainwindow.cpp:1706`), and a read-back where the dialog is accepted (`:1887-1909`). `lAnalysisPath`
is the clearest example to copy.

---

## 2. The experiment name

`expName` decides, through `UpdateDataPaths()` (`mainwindow.cpp:2109`):

| what | value |
|---|---|
| `expDataPath` | `<masterExpDataPath>/<expName>` |
| `rawDataPath` | `<expDataPath>/data_raw/` — on the PC whose `PCName` environment variable is `solaris-daq`: `<expDataPath>/` |
| `rootDataPath` | `<expDataPath>/root_data/` — on `solaris-daq`: `/mnt/data1/<expName>/` |
| board settings files | `<expDataPath>/Settings/` |
| raw file names | `<expName>_<runID>_…` |
| elog logbook | `expName`, unless `ElogNameSameAsExp` is off (`GetElogName()`, looked up at every elog write) |

`runID` and `elogID` belong to the experiment and are kept in its `expName.sh` (section 3).

### Three ways the experiment changes

1. **At startup.** `LoadProgramSettings()` reads `expName` from `programSettings.txt` and calls
   `UpdateDataPaths()`; the constructor then calls `LoadExpNameSh()` (`mainwindow.cpp:348`).
2. **Program Settings → OK and Save** (`ProgramSettingsPanel`, `:1886-1941`). The Exp Name box is
   an ordinary field: OK takes its text as `expName` if it passes the name check below (otherwise
   the old name is kept and the reason logged), saves the file, then `UpdateDataPaths()`,
   `CreateRawDataFolder()`, `LoadExpNameSh()`. No git, no symbolic links.
3. **The New/Change/Reload Exp dialog** (`SetupNewExpPanel`, `:2205`), below. It adds the git
   branch and the symbolic links in the analysis folder.

### The New/Change/Reload Exp dialog

The whole flow, from pressing the button to the experiment the DAQ ends up in. The steps are
described one by one below.

```mermaid
flowchart TD
  btn["Press New/Change/Reload Exp<br/>(digitizers closed)"] --> open["In analysisPath:<br/>git fetch<br/>git branch -a<br/>git status --porcelain --untracked-files=no"]
  open --> reload["LoadExpNameSh()<br/>re-reads expName.sh: this is the Reload"]
  reload --> clean{"Tracked files<br/>modified?"}
  clean -->|"yes"| onlyCancel["Only Cancel is enabled"]
  onlyCancel --> cancelEnd
  clean -->|"no"| choose{"User presses"}
  choose -->|"Cancel"| cancelEnd(["Nothing more changes"])
  choose -->|"Change, branch from the list"| chg
  choose -->|"Create, typed name + Enter"| chk{"Name passes<br/>CheckExpName()?"}
  chk -->|"no"| refused(["Refused, reason logged"])
  chk -->|"yes"| same{"Same as the<br/>current expName?"}
  same -->|"yes"| already(["Already at this branch"])
  same -->|"no"| exists{"Equal to an entry<br/>of git branch -a?"}
  exists -->|"yes"| chg
  exists -->|"no"| setNew["expName = name, runID = -1, elogID = 0<br/>data folders, expName.sh"]
  setNew --> git1{"Use Git<br/>ticked?"}
  git1 -->|"no"| ignore
  git1 -->|"yes"| repo{"git branch -a<br/>printed anything?"}
  repo -->|"no"| gitInit["git init -b name"]
  repo -->|"yes"| newBranch["git checkout -b name"]
  gitInit --> ignore
  newBranch --> ignore
  ignore[".gitignore written if absent"] --> git2{"Use Git<br/>ticked?"}
  git2 -->|"yes"| commit["git add -A<br/>git commit --allow-empty"]
  commit --> remote{"git remote<br/>prints a name?"}
  remote -->|"yes"| push["git push --set-upstream remote name"]
  remote -->|"no"| finishNew
  push --> finishNew
  git2 -->|"no"| finishNew
  finishNew["Elog reminder, symbolic links,<br/>save settings, Open Digitizers on,<br/>InfluxDB point"] --> newEnd(["New experiment"])
  chg["remotes/origin/X becomes X<br/>git checkout X, even without Use Git"] --> chgRest["Paths, data folders, symbolic links,<br/>save settings, LoadExpNameSh(),<br/>InfluxDB point"]
  chgRest --> chgEnd(["Switched experiment"])
```

No git step checks git's answer: the flow carries on, and the log reports the step, whether git
did it or not (see [issues.md](issues.md#newchangereload-exp)).

**When the button is available.** Off while the digitizers are open (`OpenDigitizers`, `:939`), on
after `CloseDigitizers` (`:1153`). `LoadProgramSettings` (`:2090`) and Program Settings OK (`:1941`)
turn it off when `analysisPath` is empty; `CloseDigitizers` turns it on without that check.

**Opening the dialog** runs, with `analysisPath` as the working folder:

```
git fetch                                           # so remote branches are visible
git branch -a                                       # existing experiments
git status --porcelain --untracked-files=no         # must be empty
```

and then `LoadExpNameSh()` for the current experiment, before the dialog is shown and whatever the
user then chooses. This is the "Reload": there is no separate button.

The dialog shows the analysis path, the data path, the free space of the root file system
(`QStorageInfo::root()`), the current branch, a **Use Git** box (ticked at every opening), the
other branches with a **Change** button, a name box with a **Create** button (enabled once Enter
is pressed in the box), and **Cancel**.

- If `git branch -a` prints nothing, the folder counts as "no git repository": the branch list is
  off, Create is still possible.
- If the repository is not clean (tracked files modified), everything except Cancel is off.
  Untracked files do not count.
- The branch list leaves out the current branch, `HEAD`, and any entry whose text contains the
  current branch name (meant for `remotes/origin/<current>`).

**Change** → `ChangeExperiment(branch)` (`:2630`):

1. For an entry like `remotes/origin/X`, the name is the part after the last `/`.
2. `git checkout <name>` — whether or not Use Git is ticked. For a remote-only branch git makes the
   local tracking branch.
3. `UpdateDataPaths()`, `CreateRawDataFolder()`, `CreateDataSymbolicLink()`, `SaveProgramSettings()`.
4. `LoadExpNameSh()`: `runID` and `elogID` come from the experiment's own `expName.sh`.
5. InfluxDB point `RunID,start=0 … comment="Switched to experiment [<name>]."`.

**Create** → `CreateNewExperiment(name)` (`:2511`):

1. Refuses a name that fails the name check below, and the current name. A name equal to an entry
   of `git branch -a` goes to Change instead.
2. `expName = name`, `runID = -1`, `elogID = 0`; `UpdateDataPaths()`, `CreateRawDataFolder()`,
   `WriteExpNameSh()`.
3. If Use Git: `git init -b <name>` when there is no repository, else `git checkout -b <name>`.
4. `.gitignore` written if absent (Use Git or not): `data_raw`, `root_data`, `*.root`, `*.d`, `*.so`
   — data and build products are not versioned.
5. If Use Git: `git add -A`, `git commit --allow-empty -m "initial commit."`, and when `git remote`
   prints a name, `git push --set-upstream <remote> <name>`. `--allow-empty` makes the commit, and so
   the branch, exist even when nothing changed.
6. Logs a reminder to create the elog logbook by hand: the DAQ cannot create one.
7. `CreateDataSymbolicLink()`, `SaveProgramSettings()`, Open Digitizers turned on.
8. InfluxDB point `RunID,start=0 … comment="New experiment [<name>] was created."`.

**Cancel** changes nothing, apart from the reload done when the dialog opened.

Every git call waits with `waitForFinished()` (30 s at most each) on the GUI thread; their exit
codes and error output are not read, so the log reports the step whether git did it or not.

### Consequences worth knowing

- Switching experiments switches a git branch, so **uncommitted analysis code follows you** or
  blocks the switch — a modified tracked file in the analysis folder blocks New/Change for the DAQ.
- **The name check** (`CheckExpName()`, top of `mainwindow.cpp`), used by Create and by Program
  Settings: 1–64 characters, only letters, digits, `.`, `_` and `-`; starting with a letter or a
  digit; not ending in `.` or `.lock`; no `..`; not `HEAD` in any case. The name is a git branch, a
  folder name, a value in `expName.sh` that shell scripts `source`, part of every raw file name and
  a quoted InfluxDB field, and these characters are safe in all of them.
- Nothing commits automatically *during* a run — only at experiment creation. Analysis code changes
  made while running are yours to commit.

Known problems in this flow are listed in [issues.md](issues.md#newchangereload-exp).

---

## 3. `expName.sh`

Written by `WriteExpNameSh()` (`mainwindow.cpp:2490`) to `<rawDataPath>/expName.sh`, reachable from
the analysis folder as `data_raw/expName.sh`:

```
expName=<expName>
runID=<runID>
elogID=<elogID>
#------------end of file.
```

**Written** at Create, at every Start with Save ticked (`StartACQ`, after `runID` is increased),
and by `LoadExpNameSh()` when the file is missing (with `runID = -1`, `elogID = 0`).

**Read** by `LoadExpNameSh()` (`:2444`) at startup, after Program Settings OK, at Change, and when
the dialog opens. It reads the first three lines **by position**, takes the text after `=`, and
removes spaces and `"`. Line 1 sets `expName` as well, without recalculating the paths.

It is the DAQ's own record of where the experiment is (the next run number survives a restart),
and the file the analysis side reads to know the experiment name and the latest run.

---

## 4. The analysis folder

Set as `analysisPath` (line 4 of the settings file). What the DAQ does there:

```
<analysisPath>/
├── working/
│   ├── Mapping.h          <- read by the DAQ, defines the SOLARIS panel
│   └── Settings/          <- register dumps saved from the SOLARIS panel
├── data_raw   -> <rawDataPath>                      (symlink, git-ignored)
├── root_data  -> <rootDataPath>                     (symlink, git-ignored)
├── .gitignore                                       (created if absent)
└── (your analysis code)                             (versioned)
```

**The symbolic links** are made by `CreateDataSymbolicLink()` (`mainwindow.cpp:2694`), at Create
and Change only, so analysis code can use `../data_raw/` and `../root_data/` wherever the data
really are. They are git-ignored, so they do not follow the repository to another machine.

**`working/Mapping.h`** is read by `CheckSOLARISpanelOK()` (`mainwindow.cpp:1284`) into
`mapping[digi][channel] -> detector ID`, plus `detType`, `detGroupID` and `detMaxID`, for the SOLARIS
panel. It is a C++ header because the offline analysis includes the same file — one channel map
for DAQ and analysis.

**Register dumps** go to two `Settings/` folders. The SOLARIS panel saves to
`<analysisPath>/working/Settings/`. The boards' settings files, compared with the boards at open
(when they differ, offered for restore, or to be updated from the board) and used by the settings
panel's Save/Load, are in `<expDataPath>/Settings/` (`MainWindow::OpenDigitizers`). During a run,
`StartACQ` also writes a settings snapshot next to the data (`<expName>_<runID>XSetting_<SN>.dat`),
so a run's raw files and the configuration that produced them stay together.

### What the analysis side uses

For `~/SOLARIS_Analysis` (the SOLARIS analysis repository), everything goes through the two links:

| file | used by |
|---|---|
| `data_raw/*.sol` | the event builder and sorting scripts |
| `data_raw/expName.sh` | `SOLARIS.sh`: `ShowRunSize` sources it for `expName` and `runID` (`latest`) |
| `data_raw/RunTimeStamp.dat` | `SOLARIS.sh`: `ShowRunTimeStamp` |
| `root_data/*.root` | `armory/GeneralSortAgent.C`, `working/*.C` |
| `working/Mapping.h` | the analysis code (same file the DAQ reads) |

The analysis repository has its own `SetupNewExp` script that does the same job as the dialog from a
shell: fetch, clean check, branch, data folders, symbolic links, an InfluxDB point, commit and
push. It writes its own `working/expName.sh` (with a `#!` first line and extra `rawDataPath`,
`rootDataPath` lines), a different file from the DAQ's `data_raw/expName.sh`; the DAQ does not read
it.

---

## Putting it together: starting a new experiment

1. Set `analysisPath` and `masterExpDataPath` in Program Settings.
2. Close the digitizers, open New/Change/Reload Exp. Commit or undo any change to tracked files in
   the analysis folder first, or the dialog allows nothing.
3. Type the name, press Enter, then Create. The name becomes the git branch, the data folder
   under `masterExpDataPath`, `expName` in the settings file and in `expName.sh`, and — unless
   `ElogNameSameAsExp` is off — the elog logbook name.
4. **Create the elog logbook by hand.**
5. Put `Mapping.h` in `working/` before opening the SOLARIS panel.

## Related

- `sol-file-format.md` — what lands in `data_raw/`
- `settings-system.md` — the `.dat` register dumps in `Settings/`
