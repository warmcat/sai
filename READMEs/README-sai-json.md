# .sai.json format

Projects can inform Sai of what build and test variations they want to run
on push using a `.sai.json` file in the top level dir of the project.

The git push hook isolated this file from the pushed tree and passes it to
the sai-server along with the rest of the push notification information in
a signed JSON structure.

## Simple .sai.json file

```
{
	"schema": "sai-1",

	# comments are OK
	#
	"platforms": {
		"linux-ubuntu-xenial-amd64": {
			"build": "mkdir build destdir;cd build;export CCACHE_DISABLE=1;cmake .. ${cmake};make -j;make -j DESTDIR=../destdir install && ctest -j4 --output-on-failure"
		}
		# you can continue to list platforms here
	},

	"configurations": {
		"plain": {
			"cmake":	"",
		}
	}
}
```

The effect of the above is a single build using a `linux-ubuntu-xenial-amd64`
platform builder with the arguments

```
	mkdir build destdir;
	cd build;
	export CCACHE_DISABLE=1;
	cmake ..;
	make -j;
	make -j DESTDIR=../destdir install &&
	ctest -j4 --output-on-failure
```

### Platforms section and default

In the top level `"platforms"` section you describe the different build
platforms you want to build and test on... the specified platforms must have
builders that have connected themselves to the sai-server.

If you don't give a `"default": false` entry in the platform definition, the
platform is assumed to apply to all the configurations listed afterwards.  If
you do set `"default": false` on a platform, it's taken to mean you will list
configurations you want it to apply to manually and that platform is not
automatically used otherwise.

### Configuration section

#### cmake

The configuration section lists build variations, the `"cmake"` entry allows
you to give additional cmake options like `-DSOMEFEATURE=1` that together define
the build variation.  These are applied additionally to the platform-specific
cmake options where the `${cmake}` token appears.

#### platforms

You can also give a `"platforms"` entry in each configuration specifiying which
platforms should build this configuration in a comma-separated list.  If you
don't give a `"platforms"` entry on a configuration, all default platforms will
be applied.  You can also list additional, non-default platform names you
want to apply, like

```
		"platforms":	"windows-10, linkit-cross, linux-debian-buster-arm32"
```

those will be applied on top of the defaults.  Other options are to disable
given default platforms:

```
		"platforms":	"not linux-ubuntu-xenial-amd64"
```

or to disable all default platforms and just use the specified ones:

```
		"platforms":	"none, windows-10"
```

#### artifacts

You can also give a comma-separated list of build artifacts, these are
arbitrary binary files which will be uploaded to sai-server and made available
for download over https.

```
		"artifacts":	"build/*.rpm, build/libwebsockets-*, build/coverage-summary.json"
```

Each is a path relative to the dir the build steps start in, whose last part
is a filename or a glob with one `*` in it.  They're looked for after each
step, including one that failed, so a failing step can still leave its
evidence; the step is still reported as failed once they're uploaded.  They
aren't looked for after a step that was stopped, eg, by a user or to make way
for real work.

Anyone who can see the task can download its artifacts, so don't make
anything an artifact that shouldn't be public, eg, the reports about what a
fuzzer found (see [README-findings.md](README-findings.md) for those).

#### after

A configuration can run after another one, eg, to test on windows what a
linux task cross-built for it.  The build steps come from the platform as
usual, so the tests want a platform of their own, which the windows builder
offers as well as any it builds on:

```
	"platforms": {
		...
		"w11/x86_64-amd/mingw64-test": {
			"default": false,
			"build": [
				"cd /d %SAI_INPUTS_DIR% && for %%f in (*.zip) do tar -xf %%f",
				...
			]
		}
	},

	"configurations": {
		...
		"mingw64-test": {
			"after":	"mingw64-cross",
			"platforms":	"none, w11/x86_64-amd/mingw64-test"
		}
	}
```

Its tasks are created with the event like any other, but they're "gated": they
aren't offered to builders until the task of the configuration they name has
succeeded.  If that task fails or is cancelled, they're cancelled too, and say
why in their log.  If it's built again, they wait for it again, and if they
had already run, they run again after it.

The configuration named has to have a task in the event on just one platform,
so it's clear which task to wait for, and it can't run after anything itself.
Otherwise the configuration that runs after it can never run, and has no tasks
in the event, eg, when the one it names is restricted to other branches.  It
doesn't get any idle tasks.

A casual task (see [README-adhoc-builds.md](README-adhoc-builds.md)) of a
configuration that runs after another needs a casual task of that one queued
on the branch first.

##### Its inputs

Before the first step of a task that runs after another, its builder fetches
the artifacts (see below) of the task it runs after directly from sai-server,
the same way artifacts are uploaded.  They're from that task's latest run, the
one that succeeded, and if it uploaded the same name more than once, eg, after
two of its steps, the last one.  The build steps find them in the dir named
by `SAI_INPUTS_DIR`, with the names they had there.  Eg, above, if
`mingw64-cross` packages its build with `cpack -G ZIP`, the first step unpacks
it: on windows the steps run in a .bat, hence the `%%f`.

The dir is in the task's job dir, beside its checkout rather than in it, and
is fetched afresh for each run of the task.  It only appears once everything
has arrived, and if it can't be fetched, after a couple of tries, the task
fails saying why.  Artifact names that aren't plain, eg, starting with a `.`,
or that windows can't have as a file name, aren't fetched.

Older builders don't know to fetch them, and run the task without them.

#### idle

A configuration can also ask for idle tasks, eg for long-running fuzzing, with
the number of them to create on each platform it applies to:

```
		"idle":		4
```

Besides the configuration's normal task, each event then has that many idle
tasks ("lanes") for it on each platform.  They do not count towards the
event's result, and only run in time builders would otherwise spend idle,
when the builder conf allows it.  See [README-idle.md](README-idle.md).

#### pool

A configuration can name a pool, a set of files shared by the repo's tasks
that the builders keep synced through sai-server, eg, a fuzzing corpus:

```
		"pool":		"fuzz"
```

See [README-pool.md](README-pool.md).
