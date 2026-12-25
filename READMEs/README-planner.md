# The planner

sai-server decides how each step of a task runs on a builder from what the
same step took there before.  Nothing about a builder's capacity is
configured: how many cores it really has, how many are left when a VM has
some, whether a step even uses `SAI_PARALLEL`, and how much memory it wants at
each `SAI_PARALLEL`, all differ per step and per builder platform, and all
show in the measurements.  So sai measures, and decides from the measurements.

Today the planner decides, each time a step could start on a machine, whether
it starts now and with what `SAI_PARALLEL`, from what the machine gets done at
each load and how the step uses `SAI_PARALLEL`; and which task each platform
takes next across every open event, saying why and when each event should
finish.  The builder's `instances` still caps how many tasks it runs at once,
but the planner usually stops offering before that.

## What's recorded

Every step a builder completes sends sai-server a row for the build metrics
db, `<sqlite3-path>-build-metrics.sqlite3`, with

|column|meaning|
|---|---|
|`key`|hash of the builder platform name, the task name and the project: all the runs of this task on this platform, whatever ref they built|
|`step_hash`|hash of the step's line of the build; `git-mirror` and `git-checkout` for sai's own two steps|
|`ref`|the ref it built, so a lookup can prefer rows from the same ref|
|`hardware`|the machine the platform runs on, see "Builder hardware" in the main README|
|`parallel`|the `SAI_PARALLEL` it ran with|
|`wallclock_us`, `us_cpu_user`, `us_cpu_sys`|how long it took, and how much cpu it used doing it|
|`peak_mem_rss`|the most memory its process tree had resident at once|
|`stg_bytes`|the job dir's size when it finished|
|`cotenants`|the most other steps that were running at once on any platform of the same sai-builder while it ran, or -1 from a builder from before this, which couldn't say|
|`cotenant_parallel`|the most those other steps' `SAI_PARALLEL`s added up to, or -1|
|`demand`|added by sai-server: what the step counted as on its machine, its `SAI_PARALLEL` if it uses `SAI_PARALLEL`, the cores it was seen using, rounded up, if it runs wide whatever it's given, else 1|
|`load_x100`|added by sai-server: the mean demand the machine carried while the step ran, x100, or -1 if it couldn't say|
|`eff_x1000`|added by sai-server: what each unit of the step's demand got of a core, x1000, its work over its wallclock over its demand, for a step known to use `SAI_PARALLEL` and given `SAI_PARALLEL=2` or more; 0 for a row that says nothing about how the machine was shared, a step that doesn't use `SAI_PARALLEL`, a first run, a git step or an idle slice|

The last three are the row's account of itself, see below; the planner
reads `demand` and `load_x100`, and draws the machine's curve from the
rows' cpu and wallclocks together rather than from `eff_x1000`.
`load_x100` comes
from the server's own account of what it had running on the machine, not
from the builder: `cotenants` is a peak, and a long step's company changes
while it runs.

Rows from a builder that hasn't been updated yet arrive in the old shape,
identifying their step by its index, and are keyed from their task as they
arrive, as the rows from before the change were when sai-server started.

Keying on the step's text rather than its place in the build means editing
the build to add or remove a step leaves the other steps' history where it
is, and keying without the ref means a new branch starts with its task's
history from the branches before it.

The newest 8 rows are kept for each key, step and `SAI_PARALLEL`, so every
point on a step's `SAI_PARALLEL` curve is kept, however long ago it was
measured.  The newest row from a run alone is kept as well, whatever its age.


## What's sampled while steps run

The rows above are a step's totals once it's over, and what the planner
believes about a machine is made from them.  To see how well those beliefs
serve, the machines also say what they were doing as it happened, which
nothing the planner believes goes into.

While a builder has any step running, every 5s it sends each sai-server with
a step there a sample: what the machine counted over the interval, and what
each of that server's steps did in it.  sai-server keeps them for 14 days in
`<sqlite3-path>-samples.sqlite3`, stamped with its own clock as they arrive.
Everything is the amount in the interval, not a running total, so rows add up
over any span and a lost sample is only a gap.

`samples` has a row for the machine

|column|meaning|
|---|---|
|`hardware`, `unix_ms`|the machine, and when the interval ended|
|`ms`|how long the interval was|
|`cores`|how many it has|
|`busy_x1000`, `iowait_x1000`, `steal_x1000`|the share of all its cores' time spent running anything, idle with io outstanding, and taken by a hypervisor, x1000.  It's the whole machine, so includes what isn't sai's|
|`cpu_stall_us`, `io_stall_us`, `mem_stall_us`|how long something on it was held up for want of a cpu, of io, or of memory|
|`io_full_us`, `mem_full_us`|how long everything on it was|
|`mem_avail_kib`, `mem_total_kib`|its memory, at the end of the interval|
|`running`, `parallel`|the steps running on it for any server, and what their `SAI_PARALLEL` added up to|
|`have`|which of this could be measured there: 1 the cpu shares, 2 the stall times, 8 the memory|

and `step_samples` a row for each step it had running

|column|meaning|
|---|---|
|`hardware`, `unix_ms`|as its machine's row|
|`task_uuid`, `step`|the step, numbered as in the build metrics|
|`parallel`|the `SAI_PARALLEL` it has|
|`ms`|how much of its run the row covers: less than the machine's for the row a step starts in|
|`cpu_us`|the cpu time everything in it used|
|`cpu_stall_us`, `io_stall_us`, `mem_stall_us`|how long something in it was held up for want of each|
|`rd_bytes`, `wr_bytes`|what it read from and wrote to disk|
|`mem_bytes`|the memory it was charged with at the end of the interval|
|`have`|1 `cpu_us`, 2 the stall times, 4 the io, 8 the memory|

Without its `have` bit, a 0 means nobody could say.  A step's rows in order
are the shape of what it used over its run: `cpu_us` over `ms` is the cores
it kept busy, `io_stall_us` near `ms` says it was waiting for the disk, and
`cpu_stall_us` says it had things ready to run that didn't get a core, ie,
the machine was given more than it could run at once.  The machine's
`busy_x1000` over the time an event had it is how much of the machine the
event managed to use, eg

```
select hardware, sum(busy_x1000 * ms) / sum(ms) / 10.0 as busy_pct,
       sum(ms) / 60000 as minutes
  from samples where unix_ms between ?1 and ?2 group by hardware;
```

Time on a machine with no rows was time it had no step running at all.

What can be measured depends on the builder:

 - a step's own figures come from its cgroup, so only on Linux.  Where the
   builder couldn't give its steps cgroups of their own kind (it has to
   start as root to arrange that), only their cpu time is counted.  On
   other OSes the step is still listed, with `have` 0.

 - the stall times are the kernel's pressure stall information: it needs
   `CONFIG_PSI`, and on distros that build it disabled by default, eg, RHEL
   and its rebuilds, `psi=1` on the kernel commandline.  `cat
   /proc/pressure/cpu` on the builder says if it's there.

 - a step's disk bytes need the cgroup `io` controller, `CONFIG_BLK_CGROUP`,
   and its memory the `memory` one; `cat /sys/fs/cgroup/cgroup.controllers`
   on the builder lists what its kernel has.

 - macOS, Windows, FreeBSD, NetBSD and OpenBSD builders report the
   machine's busy share only; Solaris reports which steps were running and
   nothing measured.  An event's page shows a machine's time that wasn't
   measured as that, not as idle.

A builder only sends samples to a sai-server that says it keeps them, and a
sai-server ignores what an older builder doesn't send, so the two can be
updated in either order.

### How busy an event kept its machines

An event's page shows what the samples say of it, in a strip above its tasks.
Closed, it's one figure for each kind of machine that built it, a pool of VMs
being one kind: the share of its cores that were busy, from the first sample
of one of the event's steps on the machine to the last.  That is the number to
improve: a machine that spent the event at 60% had four tenths of itself
unused while the event was waiting on it.

Open, each machine has a row on a time axis they all share, the busy share of
its cores from 0 to 100% in slices of 15s or so, so a hole on one lines up
with what the rest were doing.  Pointing at a row says the time, the busy
share and how many steps were running, on a line under the strip's heading.
The tasks pane keeps two heights, the one it's dragged to with the strip
closed and the one with it open, and snaps between them as the strip is
opened and closed; the first time it's opened it grows by what the rows need.  The paler band is the machine's span
for the event.  A builder samples only while a step is running on it, so a
slice with no sample in it is one where the machine had none of our steps to
run, and it counts as idle: time a machine sits between an event's steps is
what this is for finding.  The busy share is the whole machine's, so on a
machine building two events at once each event's strip shows both.

A stretch of 3 minutes or more with none of the event's steps running on any
machine, as while a newer push to its branch went first, or when the rest of it was
built hours later, isn't time the event kept a machine waiting, so it's cut
out: the time axis goes straight on from where its steps ran again, and the
machines' spans and busy shares don't count it.  Each cut is a dashed line
down the rows, and they're listed, or summed up when there are many, under
them.

sai-web answers the browser's `com.warmcat.sai.occupancy` for an event it may
see from the samples db directly, read-only, see `src/web/w-occupancy.c`.

## How much to run at once

Two things are decided together whenever a step could start on a machine:
whether to start it now at all, and what `SAI_PARALLEL` to give it.  Both are
judged by one measure, how much work the machine gets done per unit of real
time, and the planner is after the most of that, not an explanation of it.  It
never has to be told how many cores a machine has, how many a VM really gets,
or which steps use `SAI_PARALLEL`: those show in the rows, and in no other
way.

**A step's work** is its reference cpu time, the least cpu it has ever been
done in on that platform.  Using the cpu a run actually burned would credit
a thrashing machine with more work for the same build; the reference is the
same whatever the run.  A step's first row stands in for its reference until
a smaller one comes.

**The machine's capacity.**  Cpu time can't exceed cores x wallclock, so a
row's cpu over its wallclock is cores the machine delivered to that step at
once, a floor under what it has; rows that ran alongside each other for at
least half of both their lengths add up, since averages summed over a lesser
overlap could come to more than the machine has.  The most seen is the
machine's capacity, and the planner never has to be told it: it's found by
modulating `SAI_PARALLEL`.  A step that uses `SAI_PARALLEL` may run at any
`SAI_PARALLEL` up to the most it has run with, and at the rung above that when
its biggest `SAI_PARALLEL` delivered 10% more cores than the rung below did,
so `SAI_PARALLEL` climbs a rung at a time while climbing pays, and stops where
it doesn't, whether that's the step running out of parallelism or the machine
out of cores.  The rung above is only taken when nothing running has a finish
to lose by it.  A step never run with `SAI_PARALLEL=2` or more runs the
biggest rung within the machine's capacity, or `SAI_PARALLEL=2` when nothing
has been measured on it, to find out.

**The machine's curve.**  Each row also says the mean load the machine carried
while the step ran, where load is the demand of every step in flight on every
platform of the machine, counted from the server's own offers and the rows
that end them, idle slices included.  A step's demand is the `SAI_PARALLEL` it
was given if it uses `SAI_PARALLEL`, the cores it was seen using, rounded up,
if it runs wide whatever it's given, else 1.  For a step known to use
`SAI_PARALLEL` and given `SAI_PARALLEL=2` or more, the row says what each unit
of its demand got of a core, its work over its wallclock over its demand; a
step that doesn't use `SAI_PARALLEL` says how fast it ran, which is its own
affair, and a step's first run can't tell the two apart, so neither says
anything about the machine. That is the row's own account of itself, and it's
kept with the row.  What the machine's curve is drawn from is the rows
together, filed by the load each ran at, rounded to the nearest of 1, 2, 3, 4,
6, 8, 12, 16, 24, 32, 48 and 64, and two things are kept at each load, which
are different kinds of measure.  The first is the cores the machine was seen
keeping busy at once there, the row's cpu over its wallclock with its
company's added up as for the capacity.  Each such sum is a floor, since the
rows beside it that hadn't landed yet aren't in it, so the most of the floors
is nearest the truth, and that over the load is what each unit keeps busy
there.  No one step's share says much, a `SAI_PARALLEL=16` step that only
turns a third of its jobs into work shows a third of the machine on its own,
but the sum of what was running does.  The second is what a unit of work costs
the machine at that load: the row's cpu against its reference work.  A machine
that thrashes burns as much cpu as ever and gets less done with it, and only
the reference says so.  That is a ratio that holds for the one run, and the
most of them would be the least-thrashed moment the machine ever had at the
load, not what it does there, so the mean is kept, weighted by work: all the
cpu the rows at the load burned over all the reference work they got done.
Load x what each unit keeps busy, at most the capacity, over what a unit of
work costs, is what the machine delivers at the load, in cores of work: a
machine that thrashes at a load is as busy as ever there and delivers less,
and that is what makes a higher load a worse one. Contention only costs, so
each unit keeps at least as much busy at a load as at any higher load that has
rows, and a unit of work comes no dearer, and that is what a load is credited
with: a load below the core count can only be filled by steps that wanted that
little, so on its own it says what they wanted, not what the machine has, lone
cmakes putting an 8-core machine's load 1 at half a core when its compiles at
load 8 show each unit keeping three quarters busy.  A load with no rows at or
above it is assumed as good as the nearest load below it that has some, and a
load seen few times a little better than it was: a tenth better once, less
with more.  Rows older than 14 days don't shape the curve when the server
starts.

**One machine over again.**  The VMs `sai-virt` spawns from one basis image
are the same machine each time, the same cores and memory, under slot names
that come and go, `sai-vm-<basis>-<n>`.  Each of them is its own machine
for load, since each has its own cores, but what the rows say about one
holds for all of them, so they share a basis, `sai-vm-<basis>`: the
capacity, the curve, what a step typically peaks at and a load that hurt
one are learned from every slot's rows and applied to each.  The rows
stay filed under the slot that ran them.  A machine that isn't one of
those is its own basis, under its own name.  In the task's log, the lines
about load name the machine and the lines about what was learned name the
basis, which for any other machine is the same name.

**How far the load goes.**  The machine carries at most twice its capacity
in demand, so each unit has half a core: the steps on a machine are never
all busy at once, one waits on the network while another waits on the
disk, so a load past the core count gets more done than the core count
would, and twice it is as far as that is taken.  Within that, the curve
says: a load whose rows show the machine delivering under three quarters
of what it delivered at a lower load is thrashing, and the rung below it is
as far as the load goes until rows at the lower loads say otherwise.  A
machine nothing has been measured on carries 4, and no machine is held to
less than that by its capacity alone, since the capacity is a floor a quiet
machine has yet to climb.  The task's log says when a row moves the limit,
and the builder list says what it is.

**Shares.**  Besides its demand, each step in flight has an appetite, the
cores it can use: `SAI_PARALLEL` x s(`SAI_PARALLEL`) for a step that uses
`SAI_PARALLEL`, where s is how much of each unit of `SAI_PARALLEL` it turns
into work, the cores it was seen using for one that doesn't, and half a core
for a checkout until its rows say. What the machine delivers at its load is
shared out in proportion to appetite, as the kernel shares cores among
runnable processes, since a step's appetite is what it keeps runnable: a
`SAI_PARALLEL=16` compile that turns a third of each job into work has three
or four of them runnable on average, not 16.  No step gets more than its
appetite, so either the machine covers every appetite on it or every step gets
the same fraction of its own. That is what lets the load go well past the core
count: a git step waiting on the network, or a test suite sleeping on a
socket, asks for little and leaves the rest to the compile beside it, and the
compile is admitted on the strength of it.  And what the machine delivers
is never taken as less than what the steps on it can use, up to the cores it
has: a load's rows mostly come from steps that wanted as many cores as they
counted, and a test suite that counts 1 and keeps two cores busy isn't held to
one of them on a machine with six standing idle.  The server keeps account of what
each running step has had of its share, so it knows how much of its work is
left.

**The step's curve.**  The same rows, by the step's `SAI_PARALLEL`, say how
much of each unit of `SAI_PARALLEL` the step turns into work: a compile near
all of it until its dependency chains run out, a test suite none.  A step seen
using more than 1.3 cores uses `SAI_PARALLEL`; one given `SAI_PARALLEL=2` or
more that didn't is fixed, and from then on runs `SAI_PARALLEL=1` and counts
1, so a step that ignores `SAI_PARALLEL` isn't counted as if it used it.  A
step seen using more than 1.3 times the cores its `SAI_PARALLEL` allowed, on
any row, takes its width from somewhere else, a test suite run with its own
`ctest -j8`, say: it's wide, and from then on runs `SAI_PARALLEL=1`, which
makes no difference to it, and counts the most cores it was seen using,
rounded up, so the load it puts on the machine is the load it's counted at.
Counted at the `SAI_PARALLEL=1` it was given instead, six such suites were once
a load of 6 on a machine running dozens of tests at once, whose own deadlines
were then missed.  It shows as `(runs wide whatever it's given)` in the task's
log.  A step never run with `SAI_PARALLEL=2` or more runs the default `SAI_PARALLEL=2`
to find out.  Only rows taken while the step had a fair share of the machine
count towards this: at a load of no more than twice the machine's capacity in
units, so each had at least half a core, or, whatever the load, where the step
got at least half the most cores it has ever shown there, since a load of
io-bound steps is no contention and the row says so itself.  A
`SAI_PARALLEL=2` run that got a third of a core on a machine at load 12 says
nothing about the step.  And a step found fixed is only ever given
`SAI_PARALLEL=1` again, so nothing could change the verdict: when its newest
run at `SAI_PARALLEL=2` or more is older than 14 days it's given
`SAI_PARALLEL=2` once more, in case it has learned to use it or the run that
decided was unlucky.

**The decision.**  Each `SAI_PARALLEL` the step could start at is tried, and a
`SAI_PARALLEL` may start at all only where the machine gets as much done with
the step on it as without, within 2%: past that the load is over the knee, and
everything on the machine pays for the one added, so the step waits for the
load to fall.  Among the `SAI_PARALLEL` that may start, the one that gets
everything on the machine finished soonest wins.  That is found by letting
things run on from here: each step in flight, this one included, has its share
of what the machine delivers at the load, the first to finish its work leaves,
the load falls and the shares are dealt again, until every step whose work is
known is done, and the sum of their finishing times is the `SAI_PARALLEL`'s
score; a first run or an idle slice, whose work isn't known, stays for the
duration.  The sum is least when the machine is kept at work: a make started
at `SAI_PARALLEL=1` beside four that finish in five minutes would have the
machine to itself for the next ten, so the sum says to take the `SAI_PARALLEL`
that uses it, since the four lose seconds to it and the make gains minutes;
while beside four that have longer left than it has, a bigger `SAI_PARALLEL`
only puts them off, and the sum says `SAI_PARALLEL=1`.  A build step that
counts 1 and is slowed by what starts beside it is a cost in the sum like any
other, seconds for a cmake with seconds left, and not a veto: the rule that
kept such a step at seven tenths of what it gets alone held a ten-minute make
at `SAI_PARALLEL=1` to spare a one-minute cmake twenty seconds.  Among
`SAI_PARALLEL` within 2% of the best the smaller wins, so nothing is spent on
no gain, except the probe rung above, which may take a tie it reaches.  The
step's finish in that run is how long it will take, and is logged with the
start, with what the smallest `SAI_PARALLEL` that could start would have taken
when a bigger one was chosen, and quoted if the builder times the step out
anyway.  The builder stops a step at its limit, which it tells the server with
its platforms (`step_timeout_secs`, from `build-timeout-secs` in the
builder's conf, see "Step timeout" in README.md; 30 minutes when it doesn't
say): a
`SAI_PARALLEL` at which the step wouldn't be done in half the limit isn't
scored, unless the step couldn't manage that even alone, when it's held to the
limit itself; a step that would overrun the limit alone fails wherever it
runs, and isn't held at all.  Nor is a `SAI_PARALLEL` scored at which a step
already running, with what it has left to do at the share it would have left,
couldn't finish inside three quarters of its limit: what a step was given when
it started is kept when others arrive, and since that guards a hard limit it
is judged on the shares now, not on the run on.  That is only for a start
that takes some of the running step's share, more than 1% of it: one that
takes nothing from it isn't held however late the step is running, since
holding it wouldn't finish the step any sooner, and a make that was going to
take 28 minutes on one core whatever happened once kept rv2's other seven
cores, and everything waiting for them, idle for 16 of those.  A step's first run here,
whose work isn't known, isn't started on less than a core, or half the
machine's capacity when that's less, since it would only time out, and is
scored by what the machine gets done, since its finish can't be.  Each of
these waits for the load to fall, so none of them holds a step back from a
machine with no real load, where it can't.  A machine with nothing measured on
it carries a load of 4 until a row lands, and a machine that ran out of memory
or timed steps out at a load isn't put there again, see below.

A step that could start now, but only at less `SAI_PARALLEL` than there'd be
room for once something leaves, because the machine is near the most it may
carry, is run on both ways: started now with what fits, and started at each
wider `SAI_PARALLEL` at the moment the run on says there'd be room for it and
the machine would get as much done with it on.  It waits when that has
everything done 5% sooner.  The make above is how that was learned: it was
started at `SAI_PARALLEL=1` in the last unit of a load of 17, three minutes
before the cmakes beside it finished and left room for 3 or 4, and was
predicted to take 23 minutes and took 28, where its siblings took 8 to 12.

Nothing is ever run alone to be measured, and no machine is held: a step
that waits does so because every way of starting it would get less done,
it wouldn't finish, or something running wouldn't, and it is offered again
when a step on the machine ends.  A new task is admitted to a machine,
which binds it to that builder, while a step wanting a core could start
there: its git steps want less, but its build steps follow them, and a task
that checked out on a machine its build then has to wait for is stuck there,
no longer unmet, so nothing brings up another builder or VM for it.  A task
not admitted stays unmet.  Idle slices are load
on the machine and share its cores like anything else, but they fill time
real work doesn't want and give way to it: when a real step starting would
get less than it can use with the slices on the cores, one is told to stop,
as the builder would stop it for real work itself.  An idle slice asking to
start needs a whole core nothing wants, so idle can't push out idle.

The task's log says what was decided for each step, in those terms:

```
planner: step 3: SAI_PARALLEL=4 (scales with it), rv2 load 2 -> 6, gets 3.8 of 6.1 cores of work, 1:12min
planner: step 4: SAI_PARALLEL=1 (doesn't use it), rv2 load 6 -> 7, gets 0.9 of 6.0 cores of work, 41.2s
planner: step 4: SAI_PARALLEL=6 (scales with it), rv2 load 0 -> 6, gets 5.1 of 5.1 cores of work, 58.0s to see if more pays
planner: step 4: SAI_PARALLEL=8 (scales with it), rv2 load 8 -> 16, gets 2.8 of 4.5 cores of work, 6:12min; SAI_PARALLEL=1 would take 15:58min
planner: step 3: waits for rv2: at load 23 it would get 0.3 cores of work at SAI_PARALLEL=1 and take 35:22min, the builder stops it at 30:00min
planner: step 3: waits for rv2: starting this at SAI_PARALLEL=4 would leave a step that has run for 9:10min finishing at 26:40min of the 30:00min its builder allows
planner: step 3: waits for rv2: load 6 is getting 5.8 cores of work from 7.9 busy, starting this at SAI_PARALLEL=2 would make it 5.5
planner: step 4: waits for rv2: load 16 of up to 17 has room for SAI_PARALLEL=1, done in 23:33min; waiting for room for SAI_PARALLEL=3 has it done in 9:40min
planner: step 5: from this, rv2 is seen keeping 8.3 cores busy
planner: step 5: from this, rv2 is allowed up to 17
planner: step 4: from this, rv2 is seen getting 5.1 cores of work done at load 24, against 8.2 at load 12: allowing up to 16 from now
```

The builder list in sai-web says against each platform what its machine is
carrying and delivering, eg, `rv2: load 6 of up to 17, 5.8 cores of work
from 7.9 busy`, the cores of work being what the steps on it get done
between them with the cores it keeps busy, and the gap what the load costs
it; and when a step on the machine is waiting for the load to drop, the
platforms on it say so.

 The memory estimate the builder admits a step on is what the step took at the
chosen `SAI_PARALLEL` when that's known, else what it took at the nearest
lower `SAI_PARALLEL` scaled up by the increase, since a build's compilers
mostly come one per job, or what it took at a higher `SAI_PARALLEL`, which is
a safe ceiling.  A step with no rows here at all, or a task none of whose
steps have run here, is counted as what a step typically peaks at on its
machine, the middle of the rows there, until it has: left at nothing, any
number of them could start at once, and when a push starts a dozen tasks
together they do.  Not the most any step took there: on a 4GB VM that was an
asan ctest's 3.6GB, and every new task on the VM was held for the VM to empty.
The builder adds the estimates of the steps it has running and admits another
only while they all fit in what was free when it started, peaks counted as if
they come together, since they do; a step it has no estimate for at all counts
as an eighth of that.  Whatever the estimates add up to, it won't take a step
the machine doesn't have the memory for right now, with an eighth to spare, so
steps already running past their estimates stop new ones rather than the OOM
killer stopping them all. That wait is for a running step to end and give its
memory back: with nothing of the builder's running, what's free is all there
will be, and the step is taken on it, the log saying it may run short when
that's less than it's counted as.  Otherwise a step counted as more than a
small machine has free when idle would be refused every 15s for the two hours
the task keeps its job dir and then failed for not finishing.  A builder that
refuses the step for its memory, or because it's full, just ends the offer;
the step is offered again later as anything else is.

**When the OOM killer strikes anyway**, the builder sees it in the step's
cgroup and says so: the step is reported killed for memory rather than
failed, and the task goes back in the queue as a new run instead of failing
the push, since it was the plan that ran the machine out, not the code.  The
old run keeps its log, which says what happened.  A step it took with
nothing else on the machine wants more than the machine has, and fails as
any step does, rather than being requeued to die alone again.  Both ends
learn from it.
The builder's reservations added up to more than the machine could hold, so
from then on it admits steps only while they add up to nine tenths of what
they did when it struck, until it's restarted.  And the planner caps the
machine's load a rung below what it carried at the time, until the server
restarts, since whatever the rows say about its cpu, that load ran it out of
memory; the builder list says `(ran out of memory)` against its platforms.
The point is not to see it again: a step the OOM killer took means the plan
was bad.

**A step the builder times out** is the task's failure when it hangs, or
when it takes longer than the builder allows with the machine to itself.  But
when other steps shared the machine, and the step has been seen to finish,
fairly loaded, in under a third of what it ran for this time, or it ran for
twice what the plan gave it, it was starved by them: the machine was
thrashing, or there was no cpu left for it, and either way it didn't
deliver what the plan counted on.  That's
the plan's doing in the same way, so the task runs again as a new run, and
the planner caps the machine's load a rung below what it carried, with
`(timed steps out)` in the builder list.  The deadline above should keep it
from happening where the curve is known; the cap is for where it wasn't.  A step that genuinely hangs is
capped down to running alone within a few runs, and fails there.

## What runs next

Each builder platform runs one task at a time per instance, and asks
sai-server for another when one finishes.  Which of the tasks pending for the
platform it gets, across every open event, is decided by the plan, which
sai-server recomputes when tasks change state, rows land or builders come and
go, coalesced, and at least once a minute while anything runs.

The plan starts from how long each unfinished task should take on its
platform: the newest row of each of its steps there added up, as the builder
is told when offered the task.  A task with no rows yet is guessed from its
neighbours: the mean of the tasks with history on the same platform, with
what the open events' finished tasks took there counted as the middle one
of them, since one task with a wrong duration would otherwise set every
guess, and one that took over a day not counted at all; else across every
platform, else 5 minutes; the plan marks it a guess whichever it got.  A task part way
through counts only the steps it has left, and a running one what should be
left of it; one past its estimate is given a tenth of what it has taken so
far.

A platform's queue is then made in this order:

 - **on one branch, the newest push first.**  A later push to the same
   branch of the same repo is essentially a replacement for the one before:
   whoever pushed it has probably found a problem in the first and cares
   much more about the second.  The older push's tasks on the platform run
   as the newer push's tasks there are done, so if it's left alone it still
   finishes, later, and anything it finds is still found.

 - **different branches take turns.**  A push to `main-dev` and one to
   `v5.1-stable` have different consumers, and either may matter as much as
   the other, so neither waits for the other.  Each task the platform starts
   goes to whichever branch has had the least of its time: what the
   branch's running tasks there still have to do, and what has been queued
   for it ahead, each by what it should take.  So a branch whose tasks are
   long gets fewer of them, not more of the time, and a branch pushed to
   while another has the platform's slots full gets the slots as they come
   free until it has caught up.  On a tie the branch pushed to last goes
   first.  Another repo is another branch in this.

 - **within an event:** a task this builder already started and is waiting
   to continue, since its earlier steps' work is in the job dir; then the
   tasks that failed on this branch last time, so a regression shows as early
   as it can; then the longest first when the platform runs several at once,
   else in task order.

Each platform's queue is then run on from now: what's running keeps its
slots until it should be done, and each queued task takes the first slot to
come free, which says when it should start and end.  An event's ETA is when
its last task should end, and the platform that's on is what it's waiting
on.  A push puts the ETA of every older push to the same branch with work
where it has back by what it adds there, and each further push does the
same; a push to another branch puts it back by the share of the platform's
time that branch takes.  As their tasks finish the ETAs come back in.  The
tooltip on an ETA says, for the platform it's waiting on, how many newer
pushes to its branch it's behind and how many other branches it's taking
turns with.

A task this builder already started and that is waiting for its next step is
offered before the plan is consulted, as before.  Whether a step actually
starts when it comes to the top, and at what `SAI_PARALLEL`, is the machine's
decision above, and the plan says against each platform what its machine is
carrying. Idle tasks are not planned: they run when nothing else will, and
yield when something will.

How many tasks a platform runs at once is what its builder's `instances`
says, 6 when it isn't configured, which a builder new enough sends with its
platforms; for an older one it's the most the server has seen running there
since it started.  Several
builders serving one platform add up.  The ETAs assume that: a platform's
queue drains that many at a time, each task taking what it took before.

sai-web shows the plan against each event, in the sidebar and in its header:
when the planner expects it to finish and, as the tooltip, how many tasks it
has left, how many are running and how many are guesses; an event waiting on
a platform nothing serves says that instead of a time.  A builder whose
machine has a step waiting for the load there to drop is outlined, with why
in its tooltip.  None of it ticks: it changes when a new plan arrives, which
is at most every 5 seconds.

The reason a task was chosen goes in its log when it's offered, eg

```
planner: libwebsockets 5f39aa48: newest on main-dev with tasks waiting here; failed last time on this branch
planner: libwebsockets 0c5b0d5f: newest on v5.1-stable with tasks waiting here, taking turns with 1 other branch here; longest first, 2 run at once
```

What makes a plan change: a task starting, finishing or failing, a metrics
row landing for a task in it, which also replaces what that task is expected
to take, a builder connecting or going away, and a step on a machine ending.
The estimates behind it are otherwise kept for an hour.

## What's next

 - a coarse profile of a step's cpu and memory over its run, so steps whose
   peaks come at different times can be overlapped
