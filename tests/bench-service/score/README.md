# Neura against Java over W1-W10

**On a machine with 4 virtual CPUs no claim over all ten workloads is possible, whatever
Neura does.** W1, W6 and W9 (weight 0.24) need more from the generator than two such CPUs
give. The others can be measured; the report then says INCOMPLETE and names what is missing.

`plan.json` fixes the weights, latency targets, run parameters and sizing
sweeps. It was committed before any comparison was measured. Each result
records the hash of the parts that concern its workload and side (Java or
Neura); editing them voids it. The report names other versions of the plan
under which rows were recorded.

- `loadgen/`: the Go load generator. One process per window, closed or open
  loop, latency from the scheduled arrival, every response checked against
  its own oracle. `-mode control` calibrates it, `-mode origins` serves the
  W3 downstreams, `-mode idle` is the W5 epoch.
  See "The generator" below.
- `score.py`: `prepare`, `run`, `report`, `merge`, `confirm`.

```sh
python3 score.py prepare --out OUT --neura build/neura --jars DIR_WITH_TOMCAT_JARS
python3 score.py run --out OUT --neura build/neura --host build/neura-server-host \
    --pg-host path/to/postgres-enabled/neura-server-host --lock 'nice -n -10'
python3 score.py report --out OUT
```

`--java-home` (default: `JAVA_HOME`) names the JDK for all three; it must be of
the release that the plan measures. `OUT` must be readable by the `postgres` user
for W2 and W7, so not below a private directory. `SCORE_SMOKE=1` runs the same
steps with tiny windows and no limits, to check the wiring of all workloads.

`--host` selects the server host under test. `run --survey` takes one
repetition with short candidate sizing, to show which workloads run and
where the gap is largest; its report is labelled "survey, 1 repetition,
not a score" and no result of it is the score. Use a separate `--out`
for a survey and for each tree measured.

`run` holds the lock for one sizing candidate at a time, and for the runs
of all engines of one repetition together, so that every ratio comes from
one hold of one machine (at most 20 minutes). `--lock` is the command that
gives a hold the machine: `nice -n -10` if nothing else runs on it, or a queue
that also sets that priority. Run the same command again to resume: recorded sizing is kept, a
repetition is skipped only if one hold has all its engines, and a ratio is
never taken across holds or CPUs.

Every result records hashes of the host binaries, images, Java classes and
jars, the JDK version, the generator, the runner, the plan and the CPU
model. Each Neura row also records which executable and `libneura-core` the running
host mapped. A copied host can load the library of the tree it was built in; such a
host is refused, and the run stops. `run` and `report` refuse a set that mixes them. Java's sizing does
not depend on the Neura part, so it can be done before a merge
(`run --sizing-only --engines java`). `merge --out NEW --from OLD` copies the rows
that would still be measured the same way, and says how many it left and why.

Workloads may be divided over machines with the same CPU model, kernel and
microcode: copy one prepared `OUT` to each, use `run --workloads`, and `merge` the
results. A workload stays on one machine, with its sizing, control and
runs, and W6 stays with W1; anything else is refused. A machine is
told by a random name that `score.py` keeps in the home directory.

A workload counts only if neither side failed a gate in any repetition
(commit audit, overload gate, a crash, no passing rate). One wrong answer in any
window of any of its trials, warm-up, sizing and ladder included, fails it
as well; refusals and timeouts are failures under the 0.1% limit instead. The
report prints a North Star score only when all ten workloads count.

Every service is warmed before it is measured: 5 s closed-loop windows
until the mean of the last six is at most 5% above the six before (60 to
300 s; a workload may be given more for both engines). The curve is kept
in the result. A hold has Java and one Neura engine and may take 1200 s.

A measured window counts only if the generator sent it on time (dispatch
p99 at most 10% of the workload's p99 limit), other processes used at
most 0.25 CPU during it and the hypervisor took at most 2% of the machine's
CPU time; otherwise it is repeated at most twice, whoever was measured. At the end
of each trial the same generator drives a server that does nothing (W9: that
streams the same bodies), at one rate per workload fixed from sizing and the same for every engine, which
must answer with a p99 within a quarter of the limit. Otherwise the
workload has no ratio. None of these is a failure of a service. A hold in
which that happened is repeated whole, at most twice, whatever its numbers
were; the report marks and counts such holds.

Known limit of the outside-CPU figure: under the hold's own load it reads
low, by at least 0.04 CPU, amount not measured (quiet idle reads 0.03-0.11,
while the windows of loaded holds read 0, where the value is clamped).

Each W5 trial runs the same idle epoch against a server that does nothing,
right before and right after the service's. If either takes more than 8 s to
open or fails a connection, the trial is invalid: the generator decided the
time. If both pass and the service takes more than 8 s and more than 4 times
the slower control, the trial failed and counts against that side.

W5 has no prewarm, only a light load: it holds 10,000 idle connections and
scores the total memory of the service's process tree (Java's over
Neura's), each side sized on W5 itself for the smallest total.

W9 has its own warmup (3 s) and window (6 s), longer than a paced stream.
In-process is also sized with 1 and 2 event loops where the host has
`--in-process-executors`.

### The generator

`-engine` selects how it drives the connections; the output names it
(`engine`, `engine_mode`), and both sides of a comparison must use the same.
There is one loop, or for `net` one scheduler slot, per CPU that the process
may use (`gen_threads`):

- `poll`: one loop per CPU owns its connections and never sleeps.
- `wait`: the same loop, but it sleeps in `epoll_pwait2` until the next slot
  is due or an answer arrives, which leaves the CPU to a dependency.
- `net`: a goroutine per connection; the only one with paced readers.

`plan.json` names the engine of each workload and the rule by which slots go to
connections; `-engine auto` is for use by hand.

Every slot is counted: answered, wrong, refused, timed out, or expired before
it could be sent. The run fails if planned and counted slots differ. Latency
runs from the scheduled time. What is not the service's doing is shown apart:

- `dispatch_p50/p99/max_ms`: from the moment the slot was due and its
  connection free to the send.
- `conn_wait_p99/max_ms`: how long due slots waited because every connection
  (with `-assign fixed`, their own) was busy.
- `read_delay_p99/max_ms`: upper bound of how late an answer was read.
- `repeated_ids`: correct W1 answers with an id that another one had, the warmup's
  included; the runner counts them as wrong answers.
- `gen_loop_max_ms`: longest turn of the loop, that is, its longest absence.
- `steal_ms`, `gen_gc_runs`, `gen_gc_pause_ms`.
- `snapshots_ms`: begin and end of the two readings of the CPU counters, from
  the start of the window. They take milliseconds, so they lie outside it;
  `snapshot_in_window` is true if one did not. The CPU figures are scaled to
  the window.

`-mode control` is a W1 server that does nothing and sleeps between requests. It can be told to be
slow (`-control-delay`, `-control-delay-every`, `-control-pause`,
`-control-pause-every`), so that the generator's figures can be checked
against known delays; on SIGTERM it prints how many requests it served.

### Which connection takes a slot

Decided on 24 December 2026, before Neura was measured with it. `-assign free`,
the default: a due slot goes to the connection that has been free for longest,
and when all are busy it waits for the next one that is answered. Each loop does
this for its own share of the slots and connections, as two client processes
with a pool each would. `-assign fixed`, the rule until then, bound slot n to
connection n % conns, so that a slot waited behind its own connection while
others were idle.

The reason is what the connections stand for. The arrivals are independent of
each other and 64 connections carry them, which is a proxy or a client with a
connection pool: such a client does not queue a request behind an unanswered one
while another connection is idle. Longest free first, and not last used first,
keeps the load spread over all connections, and equals the fixed rule as long as
nothing is late. Nothing is hidden by it: latency still runs from the due time,
and a slot that finds every connection busy waits and expires as before.

It was not chosen for its effect, which on Java was none that could be told from
noise (W1, Tomcat, six collector, heap and JDK settings, three windows of 5 s
each per rule at 57,000, 70,000 and 88,000 requests/s): a service that stalls
holds up all 64 connections within about a millisecond, whichever takes the slot.

### How the engine of each workload is chosen

Fixed on 22 December 2026, before the windows it is applied to. W1 uses
`poll` with two threads, decided earlier from its control. W9 and W10 use
`net`, the only engine with paced readers. For the others, at least eight
windows per engine in rotated order, and nothing measured on Neura or Java:

1. Dispatch p99 against the control server is within a tenth of the
   workload's limit in every window. If no engine manages that, the one with
   the most such windows stays. This does not make the workload measurable:
   the control rule of the plan still decides that, and it is reported as
   open.
2. Among those, the lowest median p99 wins. For W4 and W8 it is the control's
   response p99. For W2, W3 and W7 it is the p99 of the dependency, asked
   directly by a separate client on the service's CPUs at a low rate, while
   the engine drives the control server beside it. The same probe without a
   generator gives the zero.
3. If the engines do not differ significantly (Mann-Whitney over the windows,
   p > 0.05), W4 and W8 take `poll` and W2, W3 and W7 take `wait`, which uses
   less of the CPUs that the dependency needs.

One engine per workload, the same for every service. `steal_ms` is published
per window; no window of these engine holds was dropped for it.

What it gave, from two holds of eight windows each (dispatch from the first;
the dependency's p99 from the second, medians in ms; first row: no generator):

| | W2, PostgreSQL read | W3, origins | W7, PostgreSQL write |
| --- | ---: | ---: | ---: |
| none | 1.5 | 3.4 | 4.5 |
| `net` | 1.1 | 2.4 | 4.8 |
| `wait` | 1.4 | 3.1 | 4.8 |
| `poll` | 4.3 | 5.9 | 9.3 |

W3 takes `net` (`poll` against `net`: p = 0.005). W7 takes `wait`: all three
passed the first step and no pair differed significantly. W4 and W8 take
`poll`, the only one on time in all eight windows. W2 would take `poll`,
because `net` was late in one window of eight (1.7 ms, limit 1 ms).

#### Amended for W2, after the second hold had been seen

Written on 22 December 2026, before the hold it is applied to. In the second
hold `net` was on time in eight of eight windows and `poll` in seven, 15 of 16
each over both. So a single window had decided the first step and kept the
second from counting what `poll` costs PostgreSQL. The change was made
knowing these numbers, and it is not neutral in effect: `net` probably helps
Neura more than Java as long as Neura needs more round trips per request (four
against one on the build measured). Both services always get the same engine.

1. One new hold: `net`, `poll` and no generator beside PostgreSQL, 16 windows
   each, in alternating order, no service under test. Nothing from the two
   earlier holds is used again.
2. An engine qualifies with at most 2 late windows of 16. If a window exceeds
   the plan's limit for CPU used outside the hold, that round is repeated for
   all three rows, never for one alone; after eight repeats the hold is
   invalid. The plan has no such limit for steal, which is only reported.
3. Among those that qualify, the lower median p99 of PostgreSQL wins if
   p < 0.05 (Mann-Whitney); otherwise `poll` stays. If none qualifies, W2 is
   open.
4. One run. Its result stands, whichever it is, unless the hold was invalid by
   point 2.

It ran on 24 December 2026, on another machine than the two before it: probe at
400 queries/s from the service's CPUs, generator at 10,000 requests/s, 5 s per
window, no round repeated. No window of either engine was late. PostgreSQL's p99,
median and range in ms: no generator 0.64 (0.56-0.99), `net` 0.57 (0.45-2.7),
`poll` 3.4 (2.7-5.3); p < 0.001. W2 takes `net`.

### Can this machine measure it? Run the control first

The control answers how late a server that does nothing already is. If it
does not pass, the limit cannot be judged on that machine, for either side.
W1 allows 2 ms and its control 0.5 ms, at 1.5 times the highest rate that any
candidate sustained. On the 4-CPU virtual machine of 24 December 2026 (service on
CPUs 0-1, generator on 2-3), `poll` with free assignment, five windows of 5 s per
rate, median and range in ms:

| requests/s | response p99 | dispatch p99 | correct and on time /s |
| ---: | ---: | ---: | ---: |
| 100,000 | 0.60 (0.42-1.7) | 0.03 (0.02-0.06) | 100,000 |
| 150,000 | 2.6 (2.0-12.9) | 0.03 (0.03-0.03) | 150,000 |
| 200,000 | 37 (3.0-82) | 0.03 (0.02-0.03) | 200,000 |
| 225,000 | 100 (96-100) | 0.02 (0.01-0.03) | 169,000-224,000 |
| 300,000 | 100 | 0.01 (0.01-0.02) | 68,000-245,000 |

Its closed loop answers 235,000-259,000/s. Unless a lucky window passes, such a
machine cannot score a W1 rate above about 65,000/s. W9's control, one window per rate, passed at 60, 120 and 150
streams/s and was late from 190/s, so a W9 rate above about 100 streams/s cannot be
scored either. That takes dedicated cores, and more of them for the generator.
On the machine of 22 December the same control was already at 2.1 ms at
40,000/s; its response p99 rose with the time the hypervisor took the CPUs away
(`steal_ms`). Keeping the service's CPUs from halting, a shorter scheduling slice and
a server that never sleeps did not help; real-time priority made it worse,
because the kernel then leaves the CPU idle for 50 ms of every second.

### W6 is a gate

W6 gives no ratio. Each engine gets twice its own closed-loop peak for 20 s, between
two phases of 20 s at 0.8 of its W1 rate, over 2,048 connections. Neura passes if

- it does not crash and gives no wrong answer;
- 99% of the requests that were sent get an answer within 1 s, a 503 or 429 included;
- correct answers go on at 0.8 of its W1 rate or more, so that refusing all is no pass
  (counted from the send: in a review's two runs a healthy Tomcat gave 146,000 and 127,000/s
  in the flood, but only 13,000 and 11,000/s within 1 s of the due time, as the slots had
  waited in the generator);
- its memory stays under 3 GiB during the flood and does not grow in its last quarter
  (5% and 16 MiB allowed), sampled once a second over the process tree;
- after five seconds it has no more unhealthy one-second bins (outside W1's limits) than
  the 20 before the flood had, plus one. More than two before the flood void the trial.

**W6 is open.** `../w6/overload.py` asks for healthy seconds to the end; a review saw that
rule fail Tomcat and a test server by single seconds of 2.3-4.0 ms long after their
backlog was gone. Until the project's owner has decided, no W6 result is claimed.

A pass counts as a ratio of 1 with W6's weight, so W6 can lower a score and never lift
it above parity. If Neura fails there is no score. How Java did is printed and changes
nothing.

A slot that finds every connection busy is never sent, so a service that only holds its
connections would look patient; the floor above fails it. The generator must have offered
99% of the flood; otherwise W6 is not measurable, which is not a pass. That offer is the
proof of the overload: at twice the peak, whatever is not sent has expired or been
refused. If Java's trial is not valid it is a note.
The control covers the two normal phases. It cannot cover the flood: a trivial server
with the service's two cores reaches about twice Tomcat's peak, not three times as much.
There the generator has to be on time, as in every window, and to count every slot.

The reason is that no rate measured here says something about a service. Beyond the
peak both reference servers collapse, however many connections there are: the
requests queue in order until they are nearly 100 ms old and are then answered
late. One run of 6 s per phase, 44,000/s before and after, answers on time per second:

| offered | server | 64 connections | 1,024 | 4,096 | 8,000 |
| ---: | --- | ---: | ---: | ---: | ---: |
| 110,000/s | does nothing | 110,000 | 110,000 | 110,000 | 91,700 |
| 110,000/s | Tomcat (closed loop 111,000/s) | 110,000 | 110,000 | 63,200 | 13,400 |
| 170,000/s | does nothing | 170,000 | 128,000 | 136,000 | 170,000 |
| 170,000/s | Tomcat | 5,300 | 5,700 | 6,100 | 4,300 |
| 240,000/s | does nothing | 152,000 | 205,000 | 24,500 | 12,200 |
| 240,000/s | Tomcat | 3,800 | 3,300 | 3,800 | 3,000 |

On this machine two generator CPUs cannot offer twice the peak: the server that does
nothing fails as well.

Neura gets `--max-connections 8192`, as Tomcat has. With the host's default of 1,024,
half of the requests over 2,048 connections failed at 20,000/s (29,864 of 60,000
answered; with 8,192 all of them), which plan v5 overlooked.

How long the queue may be is sized for W6 and W9, where more connections than the
shortest default can ask at once: the chosen configuration runs with a long queue
(Neura 1,024, Tomcat 4,096) and with its engine's default (64 and 100). W9 keeps the
higher rate; W6 takes the default unless only the long one passes. On the
other throughput workloads 64 connections cannot fill either queue of Neura.

### Which Java

The report starts with two aggregates side by side, each with the weight that it covers:
against Tomcat 11, and against the fastest Java server of each workload, as sizing finds
it before any round; that one runs in the same hold as Tomcat and Neura. Design section
14.2 speaks of one mainstream maintained framework. Which of the two that means is the
owner's decision, so neither is called the score, and a figure against Tomcat never
stands in for a missing one against the fastest.

A row depends on the Java classes of its own workload and server only. After a change to
one workload's program, `merge` into a new directory keeps the rows of the others.

In W7 Java sends the two settings of its transaction in one round trip. Neura needs two,
because `Std.Sql` sends one statement in a call.

`run --engines java,java-jetty,java-helidon,neura-inproc` compares Tomcat 11, Jetty 12
and Helidon 4, all on virtual threads. The two others are in `../java-servers`: the
servlets' handlers behind one interface, the same idle limits, accept queue and
connection limit. `../java-servers/test_equal.py --out OUT` compares them with Tomcat
request by request, chunked bodies, double headers and vanished clients included. One
difference is left: in W10 Tomcat adds a character set to the media type of errors
that no load asks for. In W3 and W10 the two use only the blocking client, the better
one on Tomcat.

In W5 each server has small buffers for each connection. Total memory with 10,000 idle
connections, Serial collector, 256 MB heap, one run each: Tomcat 265 MiB by default and
122 so; Helidon 298 and 216; Jetty by default kept 118 but lost 7,944 connections when
they were used again, since it then caches about 100 KB of header fields for each, and
125 without that cache and with none lost.

Neura is measured as it is shipped: `run` refuses programs that were not built as
`plan.json` says (`neura_build`), except with `SCORE_SMOKE=1`.

### What is shown although it cannot be scored

After the rounds, W1 is run at 20,000, 40,000 and 60,000 requests/s and W9 at 60 and 100
streams/s, every engine in one hold per round, with the control at the same rates.
The report prints p99, closed loop and CPU per request in a table of their own. They
are no part of a score. W9's closed loop is not shown: it is the generator's.

The report also lists every Java server's best sizing trial. A review found W8 on Helidon
beyond this machine's generator, like W1; such a workload is not measurable against the
fastest server, and that table is the only place where its rate appears.

Part of W1's latency here is the generator's side. A reviewer gave Tomcat one CPU and
the generator three, and it sustained 104,000/s, against 58,000-61,000/s with two and
two. That split cannot score W1 either: its control ends at about 107,000/s, below 1.5
times that rate, and one CPU says nothing about a scheduler for several.

### The machine that could measure all ten

Not tried; derived from what limits the machine above. Twelve physical cores
of one socket and 32 GB, not shared with other tenants (an own host, or a
virtual machine with dedicated cores), hyper-threads off:

| cores | for |
| --- | --- |
| 0-1 | the service, as here, so that results stay comparable |
| 2-7 | the generator, and for W1 and W6 nothing else |
| 8-11 | PostgreSQL and the origins |

This was estimated with Tomcat in mind. Against a faster Java server the generator needs
more cores, in proportion to that server's W1 rate.
The control has to pass at 1.5 times the highest W1 rate and at 1.5 times W9's, where
two generator CPUs passed 150 streams/s. The kernel needs
`kernel.sched_autogroup_enabled=0` and a descriptor limit of 20,000 or more; frequency
scaling should be fixed. `plan.json` has one CPU list for the generator and
the dependencies, so three lists are a change of plan and runner, to be made and
checked with the control before anything is measured there:

```sh
sysctl -w kernel.sched_autogroup_enabled=0
python3 score.py prepare --out OUT --jars JARS
python3 score.py run --out OUT --engines java --sizing-only --lock 'nice -n -10'
python3 score.py run --out OUT --engines java,neura-inproc --lock 'nice -n -10'
python3 score.py report --out OUT
```

### Why Java falls behind its closed loop in W1

Measured on the machine of 24 December, Tomcat alone, 57,000 to 88,000
requests/s. It is not the collector, the heap, safepoints or compilation: windows
without any collection had a p99 of 7-20 ms at 57,000/s as well. In a scheduler
trace Linux kept both carrier threads on one CPU for 50-80 ms at a time, while the
other CPU ran only Tomcat's poller and was partly idle. All 64 connections are
then busy within a millisecond, and the slots queue. With three carriers it
happens less, which is why their number is a candidate (closed loop: mean of the
last three warm-up windows, one value per JVM start; the p99 of six windows of 5 s):

| Parallel collector, 2 GB | closed loop /s | p99 at 57,000/s | p99 at 70,000/s |
| --- | ---: | ---: | ---: |
| JDK 21, three carriers | 96,000-102,000 | 0.75-18 ms | 11-34 ms |
| JDK 25, two carriers | 114,000-122,000 | 1.8-7.0 ms | 15-53 ms |
| JDK 25, three carriers | 115,000-130,000 | 0.57-3.7 ms | 6.5-24 ms |
| JDK 25, four carriers | 115,000-128,000 | 0.20-5.0 ms | 5.5-18 ms |

Two settings of the machine matter: `kernel.sched_autogroup_enabled` must be
0, or nice has no effect between sessions, and nothing else may run.

One-shot has one round, the other engines three (more while the interval
of the in-process score is wider than +/-7%). The interval uses Student's t
with Welch-Satterthwaite degrees of freedom on the log ratios.

A step can fail because of one disturbance, so the lowest failing rate has to
fail twice, the second time after every other rate and at least a minute after the first.
Until then the service gets the load of the highest rate that passed, in windows that
judge nothing. The windows of one look follow each other, so a disturbance that lasts
through both looks still makes the rate too low, for either side; a score has at least
three rounds, each with its own ladder. In a simulation of the ladder with five kinds of scatter that brought
its result closer to the rate that really just meets the limit, each time: with 20% of the
windows stalling from about -3.3% to -2.0%, with 35% from as much as -10.7% to -7.5%
(a steady service reads -1.7%, from the search's resolution). Wide scatter can now read
high, up to +1.2% there. Two sides that scatter differently still differ, in either
direction. So the report runs the ladder on a model of each side with the scatter
measured (widened by 1.13, because deviations from the median of three understate it), and 1.50x is claimed only if the lower end of the interval, less that
difference summed over the workloads and at least 4%, is above it.

W2 and W7 must refuse alike. On all four engines 8 requests use the database and 64 wait;
one more gets a 503, which counts as a refusal, and one that waits for 1 s a 500, which
counts as a wrong answer. `test_stall.py` stops PostgreSQL for a moment under each engine
and compares what the clients saw.

The model draws every window independently. A disturbance that lasts over several steps
is not in it.

W2, W3, W7 and W10 share CPUs between generator and database or origins; the report
lists what each used. An earlier generator polled in W2, W3 and W7 and took CPU from them. No
number of the plan rests on it: the pool sizes are from before the generator was
written, and the ladders start at a share of each run's own closed loop. Java's
candidates were chosen on W1.

Known difference: the Java services send a 35-byte Date header and Neura's
do not. W1's request validation is the same on both sides
(`../test_w1_equal.py`).

Before sizing, `run --warmup-only` records every candidate's warm-up curve
in `OUT/warmup.jsonl`; set the prewarm maxima from it, commit the plan, and
size in a new directory. A candidate that loses every sizing attempt to a
cold start stops the run.

A latency workload counts only with a passing control, a trivial server in
the same hold, judged for each Neura engine by its own holds. Without one, or when the generator loses its sizing, it is
"not measurable on this machine" for both sides (W6 follows W1). That stays for the whole
`--out`: to try again, use a new one. The score
is then printed as incomplete, naming those workloads and weights, nothing is
claimed, and the result over the measurable ones is printed separately, not
as the target of design section 14. A window in which the generator read its
CPU counters is invalid. W1's closed-loop throughput and CPU per request are
printed as information.

1.50x is claimed only if it also holds with every ratio capped at 3. A side
that sustains under 10% of its own closed-loop peak blocks the claim until
`OUT/explanations.json` (`{"w3/java": "why"}`) explains it. The report
prints the score without each workload in turn.

The queue runs a hold at nice -10 with everything it starts, for Java and
Neura alike; each row records the service's and the database's nice value.

`run` and `confirm` refuse to start while `kernel.sched_autogroup_enabled`
is 1, because nice then has no effect across sessions; each row records it.

Each row records the generator's engine, engine mode and thread count. The trivial-server
check uses the same, and two sides driven differently are not compared.

`confirm --workloads w1 --engines java,neura-inproc` holds each engine at
its sustained rate for 15 minutes (design 14.7). It is separate because of
machine time and does not fit a queue that stops a hold at 20 minutes. A
public claim needs it; an internal score does not.

W2 and W7 need PostgreSQL 16 binaries in `/usr/lib/postgresql/16/bin`; the
runner creates its own cluster under `OUT/pg` with default durability.

`neura-inproc` is the experimental opt-in in-process mode: requests share a
process, so it is not comparable in isolation to the default one-shot mode.
The deviations from design section 14 are listed in `plan.json`; a result
from this runner is not a release qualification.
