# SOLARIS DAQ documentation

## Documents

| Document | What it covers |
|---|---|
| [run-lifecycle.md](run-lifecycle.md) | What happens between Start and Stop, in order, and which parts of that order matter |
| [threading-model.md](threading-model.md) | Every thread in the DAQ, the state it owns, and what is safe to call from where |
| [scalar.md](scalar.md) | The scalar panel: how the update works, how the Accepted rate is calculated, its cost and its rate ceiling, and which process owns each number |
| [settings-system.md](settings-system.md) | How a digitizer parameter is described, addressed, edited, cached and saved |
| [sol-file-format.md](sol-file-format.md) | The `.sol` file format written for every normal run |
| [experiment-workflow.md](experiment-workflow.md) | Experiment setup: the settings file, the experiment name and the New/Change/Reload Exp dialog, `expName.sh`, and the analysis folder |
| [online-analysis-design.md](online-analysis-design.md) | Why the online event builder and analyzer are designed the way they are |
| [issues.md](issues.md) | Open issues and behaviour not yet checked on hardware |
| [plan-dummy-generator.md](plan-dummy-generator.md) | Plan (not implemented): dummy digitizers as signal generators |
| [plan-broker-analysis.md](plan-broker-analysis.md) | Plan: moving online analysis onto the broker's published data |

Related, outside this folder: [`../README.md`](../README.md) (the project), [`../format_RAW.md`](../format_RAW.md)
(the raw endpoint blob and the `.raw` container).

This branch has no `analyzers/README.md`; `analyzers/Makefile` and `../docs/online-analysis-design.md`
cover writing an online analysis plugin.

## Principles for these documents

1. **Describe the code as it is now.** A document says what the code does today, as plain
   present-tense fact.
2. **No change history.** No "what was fixed" or "change history" sections, dated entries or
   timelines. No "was / now", "before / after", "used to", "no longer", "since the X fix",
   "old Y for comparison", commit hashes, branch names, or "abandoned on …" decision logs. History
   belongs in git commit messages.
3. **Rationale is welcome, in the present tense.** Explain why the code is the way it is, as a
   reason, not as the story of a fix. Example: "one container per column, because Qt recurses once
   per sibling while painting and 16+ boards overflow the stack."
4. **Measurements, constraints, known gaps and limits are welcome,** as long as they describe the
   current code.
5. **Refer only to what is in the repository.** Nothing points to `tests/` (it is not tracked), to
   other untracked files, to `/tmp` or scratch directories. A measured number may stay, but it is
   stated as a measurement of the system, not credited to a file the reader cannot find. `Aux/` is
   tracked and may be referenced.
6. **References must match the current code.** File names, functions and `file:line` numbers must
   point at what the text describes. When code moves, update the reference. Cite a **function name**
   in preference to a line number: `mainwindow.cpp` line references have already been found stale
   twice, and a positional citation into a file that is edited on both branches drifts by construction.

Exception: `plan-dummy-generator.md` and `plan-broker-analysis.md` are plans for code that does not
exist yet, so principle 1 does not apply to them. `issues.md` lists only open items; delete an item
when it is fixed.

### Where these documents do not yet meet principle 2

Stating this is more useful than pretending it is true. **Four of the ten documents above still carry
dated or narrative prose** — `experiment-workflow.md`, `threading-model.md`, `run-lifecycle.md` and
`plan-dummy-generator.md`. The rest follow the rule.

Recount it, do not trust this sentence — a prose count over a set of files is stale by construction,
and this one has already been wrong once:

```sh
cd docs && grep -cE '2026-[0-9]{2}-[0-9]{2}|\bused to\b|\bwas removed\b|\bnow returns\b|\bpreviously\b' \
  $(ls *.md | grep -v '^README.md$')
```

`README.md` is excluded because it quotes the banned phrases to define them — it matches its own rule.

Two of the four are broker-branch documents with no upstream counterpart, which is where the habit
came from: a port log reads naturally as "master does X, we do Y". That is legitimate content — it
belongs in `agent/AGENT.md` (findings) and the commit message, not in `docs/`. When one of these is
next opened for a real change, strip the history in the same commit rather than adding a new one.

`scalar.md` and `issues.md` do say things like "this branch has that defect" or "master fixed it
differently". That is allowed by principle 4, not a violation of 2: the sentence describes a
**present difference between two live implementations**, which a reader needs in order to not port
the wrong thing, rather than narrating when a fix landed.
