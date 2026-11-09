# Ad-hoc builds

Normally every push to a watched repo makes the git hook POST a signed
notification carrying the tree's `.sai.json`, and sai-server expands that
into an event with one task per configuration per platform.

Ad-hoc builds are the manual counterpart, from the web UI.  They run on the
real builders like any other task, but they don't count as CI for the branch.
There are two kinds:

 - **casual tasks**: an admin pushes a tree to a scratch branch, and then
   picks tasks from any event, or problems from the problems pane, to build
   their configuration and platform on that tree, as many as they like.  Eg,
   to see if a fix stops two flakes, just those two builds are made on the
   tree with the fix.  See "Casual tasks" below.

 - **clones**: an admin picks an existing task as a seed, optionally edits
   its build steps, chooses which branch's head to build, and sai-server
   creates a new event containing just that one task.

The intended workflow for a clone is

 - push the tree you want to test to a scratch branch whose name begins
   with `_`, eg, `_temp`

 - in the web UI, find a recent event for the project, right-click the task
   for the build dimension and platform you want, and choose
   "Ad-hoc build from this task…"

 - the dialog defaults to the most recently pushed `_` branch; adjust the
   build steps if needed and click Schedule

 - a new single-task event appears for the scratch branch, marked with a
   dashed border

## Casual tasks

 - push the tree you want to test to a scratch branch whose name begins with
   `_`, eg, `_temp`.  Nothing is built, but an empty ad-hoc event for the push
   appears under `_temp`, showing the hash it was pushed with, and `_temp`
   goes to the top of the branch list.  So you can see sai got the push, and
   which tree casual tasks on `_temp` will be built on.  Only the last push to
   a scratch branch is kept like that: the empty events of its earlier pushes
   go, the ones that were given casual tasks stay.

 - in the web UI, right-click a task in any event of the project, in the
   tasks pane or the task table, or where a problem was seen in the problems
   pane, and choose "CI on _temp for this".  The menu names the scratch branch
   the project was most recently pushed to.  Right-clicking the problem
   itself offers it for each configuration and platform it was recently seen
   on.

 - its configuration is built on its platform, on the tree of that push.  Do
   it for as many tasks as you like, they're scheduled together like any
   others.

 - select `_temp` in the branch list to see them: the casual tasks for one
   scratch push all go in its ad-hoc event on that branch.  A push to `_temp`
   of another tree gets an event of its own.

The task is elaborated from the `.sai.json` the scratch push came with, the
same way as for a normal push, so if the tree changes the configuration, eg,
its cmake options, that's what's built.  But only the configuration that was
asked for is built, on exactly the platform that was asked for, whatever the
`.sai.json`'s own platform selection and `branches` say; and no idle lanes.
If the pushed `.sai.json` doesn't have that configuration, or that platform,
you're told so and nothing is made.

If the push's event already has the task, the menu offers "Another try on
_temp", which keeps the tries it had, like "Rebuild this task", or "From
scratch on _temp", which removes them first, like "Remove all tries".  These
work on the casual task itself as well, as for any task.

The menu was told the hash `_temp` had when it opened; if `_temp` was pushed
again before you chose, the request is refused rather than build something
else, and you can just open the menu again.

How each request went is shown in the notice bar above the tasks pane.

## Scratch branches

A branch whose name begins with `_` is treated as scratch: sai-server records
the push (repo, ref, hash, and the `.sai.json` it came with) in its `pushes`
table but does not schedule the `.sai.json` for it, it only makes the push's
empty casual event.  So pushing to `_temp` costs nothing on the builders, the
ad-hoc dialog can offer "the head of `_temp` as last pushed", and casual tasks
can be built on it.

The git hook must still notify sai-server for `_` branches, with their
`.sai.json`, for this to work: it is sai-server that decides not to CI them.
A hook that skips refs containing `/_` itself leaves the menus saying no
`_branch` was pushed.

The `pushes` table is updated for every authenticated notification, whatever
the ref, so an ad-hoc build can also be pointed at, eg, `refs/heads/main`.
For a ref with no recorded push (an installation that predates the table),
sai-server falls back to the newest non-deleted event on that ref.

## What a clone inherits

From the seed task: the platform, the `.sai.json` configuration name (build
dimension), package deps, artifacts list and log limit.  So the new task is
shown and searched like any other task of that dimension.

From the seed task's event: the repo name and its fetch / web URLs.  The
browser never supplies a repo or a hash, only the seed task uuid, a ref and
the build script; sai-server resolves the ref to a hash itself.

The build script is the seed's *expanded* per-platform script, ie, with the
configuration's `${cmake}` etc already substituted, which is what the builder
actually ran.  Edit it freely; it is split into steps one per line, as usual.
It is limited to 4000 bytes.

Everything else is fresh: uuids, artifact nonces, state.  The seed's event is
not modified.

## Authorization

Only browsers whose websocket was established with the front-end lws-login
interceptor's admin verdict (`x-lws-login-state` 3 for sai's grant, by
default `lws-sai`, ie, the user holds it at level 2, or 4 for the `*` grant) see the context menu entries, and
sai-web refuses `com.warmcat.sai.cloneinfo`, `com.warmcat.sai.taskclone`,
`com.warmcat.sai.casualinfo` and `com.warmcat.sai.casualtask` from anyone
else, the same way it does for task reset and event delete.
See README-auth.md and the comments in `etc-sai-EXAMPLE/web/conf.d/unixskt`.

## Effects on the rest of sai

Events created this way have `adhoc` nonzero in the `events` table (the
column is added at startup on existing databases): 1 for a clone, 2 for a
scratch push's casual tasks.  Ad-hoc events are

 - excluded from the notification dedupe on hash, so a later real push of the
   same commit still gets its normal CI event

 - excluded from the project head status badge (`/status/<project>`)

 - shown with a dashed border in the sidebar event list, the event header
   and the event summary, with an "ad-hoc" tag in the header

They can be reset, deleted and inspected exactly like any other event.

## Protocol

### Clones

Browser -> sai-web:

```
{ "schema": "com.warmcat.sai.cloneinfo", "uuid": "<seed task uuid>" }
```

sai-web -> browser (answered locally from the databases):

```
{ "schema": "com.warmcat.sai.cloneinfo",
  "seed_uuid": "...", "repo_name": "...", "ref": "<seed event ref>",
  "taskname": "...", "platform": "...", "build": "...",
  "refs": [ { "ref": "refs/heads/_temp", "hash": "..." }, ... ] }
```

`refs` lists the project's `_` branches, most recently pushed first.

Browser -> sai-web -> sai-server:

```
{ "schema": "com.warmcat.sai.taskclone",
  "seed_uuid": "...", "ref": "refs/heads/_temp", "build": "..." }
```

sai-server announces the new event with the usual `sai-eventchange`, so it
appears in connected browsers without a reload.

### Casual tasks

Browser -> sai-web, as the task context menu opens:

```
{ "schema": "com.warmcat.sai.casualinfo", "uuid": "<seed task uuid>" }
```

sai-web -> browser (answered locally from the databases):

```
{ "schema": "com.warmcat.sai.casualinfo",
  "seed_uuid": "...", "taskname": "...", "platform": "...",
  "ref": "refs/heads/_temp", "hash": "...", "saifile": 1,
  "event_uuid": "<the push's casual event, or empty>",
  "task_uuid": "<the seed's taskname + platform in it, or empty>" }
```

`ref` and `hash` are the project's most recent scratch push, `ref` is empty if
there isn't one; `saifile` says if its push came with a `.sai.json`.  If the
seed task isn't stored any more, eg, its event was pruned, the answer is just
`{ "schema": "com.warmcat.sai.casualinfo", "seed_uuid": "...", "gone": 1 }`.

Browser -> sai-web -> sai-server:

```
{ "schema": "com.warmcat.sai.casualtask",
  "seed_uuid": "...", "ref": "refs/heads/_temp", "hash": "...",
  "req": "<16 hex nonce>", "fresh": 0 }
```

`fresh` 1 removes the tries of a task the event already has before it's
started again.

sai-server -> sai-web -> only the browser that sent `req`:

```
{ "schema": "com.warmcat.sai.casualresult",
  "req": "...", "event_uuid": "...", "task_uuid": "...",
  "msg": "<what happened, for the user>", "ok": 1 }
```

New events and tasks are announced with the usual `sai-eventchange` and
`sai-taskchange`.
