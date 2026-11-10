# sai-power

## Overview

sai-power is an optional helper daemon that is designed to run on the same
subnet as the builders, and be up all the time.

It has two tasks:

 - monitor the situation on sai-server on behalf of that are OFF or suspended,
   and turn them on / resume them when there are jobs they could run on the
   platforms they offer.

 - help builders who see they are idle and want to shut down, by powering them
   OFF via their smartplug a short time after requested to do so.

## Configuration of sai-power

sai-power looks for JSON config at /etc/sai/power/conf.  It looks like this

```
{
	"perms":	"sai:nobody",
	"link-key":	"<link-key>",
	"database":	"/var/lib/sai-power/power.sqlite3",
	"wol-if":	"eth0",

	"servers":	[
		{ "url": "wss://libwebsockets.org:4444/sai/power" }
	]
}
```

Key|Meaning
---|---
`perms`|`user:group` to drop privileges to
`link-key`|The fleet secret, see "Link authentication" in README.md; builders must present it to register
`database`|sqlite3 file to keep builder registrations in
`wol-if`|Network interface to send Wake-on-LAN packets from, eg when the machine has several
`servers`|The sai-servers to keep tabs on, each `{ "url": ... }` of its `/sai/power` endpoint

sai-power's conf doesn't describe the builders.  Each builder tells sai-power
how its power is controlled when it registers, from its own conf, see
"Configuration at the builder" below, and sai-power assembles its power
controllers from that.  Give it a `database`, so it remembers the builders
across a restart: without one it knows nothing about a builder that is off
until it has turned it on some other way and it registers again.

Two types of builder power management is supported

 - "suspend"... the builder will enter suspend mode by itself after it sees that it
   has been idle (there are no more jobs) for some time.  sai-power will resume it
   when jobs that it can handle appear, using WOL.

 - "tasmota"... the builder will ask sai-power to turn off its smartplug in a few
   seconds, then enter shutdown.  sai-power will turn it back on again at the
   smartplug when jobs it can handle appear at a server it knows how to use.

Some builders, eg, repurposed laptops, may suspend well but not actually have any
simple way to be powered down and turned on again (eg, only way is power key on
keyboard; battery will try to power it if you simply turn off mains power to it).
Conversely, some SBCs can be powered on and off from the mains well, turning on
automatically when power reapplied, but suspend or WOL does not work properly on
them.  So both approaches are needed.

Blade 3 SBC has another corner case, if you shutdown -h now before removing the
power, the SBC stays awake enough with power in its capacitors for many minutes
to not come back up properly when you reapply power; it reaches a kind of zombie
state where it feels it is OFF despite being powered.  You can work around this
kind of case by using shutdown -H instead, which does the OS shutdown but doesn't
ask the kernel to "turn OFF".  This drains the caps in under a second and it is
able to be managed normally then.

## Configuration at the builder

Builders that participate in sai-power management need to point to sai-power
in their configuration, for example

```
        "host":         "myhostname",
	"sai-power":    "http://10.199.0.10:3333",
```

The builder's "host" entry is matched to the sai-power configuration to allow
the builder to request sai power to turn itself off.

The builder also describes its own power control, at the top level of its
conf, and tells sai-power about it when it registers; it's the only place
sai-power learns it from:

```
	"power_controller":	"pc1",
	"power-on":	{ "type": "tasmota", "url": "http://10.199.0.240/cm?cmnd=Power%20On" },
	"power-off":	{ "type": "tasmota", "url": "http://10.199.0.240/cm?cmnd=Power%20Off" },
	"power-monitor":	{ "url": "http://10.199.0.240/?m=1" },
```

`power_controller` names the power controller the machine is behind, eg its
smartplug; builders sharing one, such as two sai-builders on one machine, give
the same name.  Without it the builder registers on a controller called
`unknown`.  `power-on` takes `type`, `url` and
`mac` (for `"type": "wol"`), `power-off` takes `type` and `url`, and
`power-off` `"type": "suspend"` has the builder suspend itself when idle.
`power-monitor` `url` is the Tasmota sensor page (`/?m=1`) sai-power polls
for the plug's power and voltage readings.  A builder in a VM spawned by
sai-virt ignores these, see README-sai-virt.md.

## Builder power control manually

Builders that are managed by sai-power are OFF a lot, basically any time it finished
building the last push until the next one, which may be whole days or more.

If you need to ssh in to them to manage them, that is inconvenient since they are
literally OFF.  Even if you caught them while on and building, they can choose to go OFF
or suspend at any time.

To simplify that case, you can manually ask sai-power to start up a builder.

```
$ wget -O- http://10.199.0.10:3333/power-on/hostname
```

You can also manually turn off the builder from the same api.

```
$ wget -O- http://10.199.0.10:3333/power-off/hostname
```

You can get a list of controllable hostnames from sai-power, this
info is coming from the JSON conf

```
$ wget -O- http://10.199.0.10:3333/ 2>/dev/null
l2,w11-l2,b32,rpi5,rv2,ubuntu_rpi4,rpi3B_netbsdBE 

Asking sai-power to do it has some advantages:

 - it will work the same no matter the details of that particular builder's
   power arrangements, ie, if suspend / resume, or needs a specific smartplug,
   sai-power knows what to do depending on the hostname (and config) while
   the "api" url is the same.

 - sai-power can remember if you did it manually (as opposed to sai-power
   starting the builder since it saw jobs available) and inform the builder
   after it starts that for this session, it shouldn't auto suspend /
   power down.

In order to reset the idle detection, you should manually use sai-power to
power down the builder.  Next time it starts, idle detection will be operational
again.


