# Sai Virtualization Daemon (`sai-virt`)

`sai-virt` is a lightweight daemon that connects to `sai-server` as a power controller/agent. Instead of managing physical power outlets or static builders, it coordinates and spawns **ephemeral Virtual Machines (VMs)** on demand.

When `sai-virt` detects a pending job queue for a platform it supports, it spawns a transient clone of a "basis" VM for that platform. Once the VM finishes the build or stays idle, it is destroyed, and the next one starts again from the pristine basis image.

To `sai-server`, each spawned VM is a machine of its own, with the cores and memory the basis domain gives it, under the name `sai-virt` gives the VM, `sai-vm-<name>-<n>`; but the planner knows every VM of one basis image is the same machine, and plans each from what all of them have done, see "One machine over again" in README-planner.md.

---

## 1. Installation & Service Setup

To run `sai-virt` as a persistent background daemon managed by systemd:

1. Build `sai-virt` by compiling the project (ensure `LWS_WITH_CLIENT`, `LWS_WITH_STRUCT_JSON`, and `LWS_WITH_SECURE_STREAMS` are enabled in `libwebsockets`).  It needs libvirt and its development headers on the virt host.
2. Copy the systemd service template to the system directory:
   ```bash
   sudo cp scripts/sai-virt.service /etc/systemd/system/
   ```
3. Enable and start the service:
   ```bash
   sudo systemctl daemon-reload
   sudo systemctl enable --now sai-virt
   ```

`sai-virt` talks to libvirt at `qemu:///system`, and listens (by default on port 8000) for http requests from the builders in its VMs (`/stay/<vm>` and `/auto-power-off/<vm>`).  Those requests are not authenticated, so it should only listen on the VMs' network: set `bind` in its conf to the libvirt bridge, eg `virbr0`, see below.  If the bridge doesn't exist yet when `sai-virt` starts, it keeps trying to listen on it until it does.

The VMs must also be allowed to reach the port.  On a firewalld host (Fedora, Rocky, RHEL...) the libvirt `default` network is in the `libvirt` zone, which doesn't allow it by default:

```bash
sudo firewall-cmd --permanent --zone=libvirt --add-port=8000/tcp
sudo firewall-cmd --reload
```

Whether the virt host itself may sleep is not something `sai` decides; disable suspend on the host OS, or eg, GNOME's login screen may suspend it while it's idle at the console:

```bash
sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target
```

---

## 2. Configuration

### Global: `/etc/sai/virt/conf`

```json
{
        "link-key":     "<the fleet link secret, as configured on sai-server>",
        "max_vms":      4,
        "bind":         "virbr0",
        "port":         8000,

        "servers": [
                {
                        "url": "wss://libwebsockets.org:4444/sai/builder"
                }
        ]
}
```

* **link-key**: The fleet link secret; `sai-server` refuses the connection without it.  It's a secret, keep the conf readable only by root.
* **max_vms**: The maximum number of concurrent VM instances allowed to run on this host.  On Linux, a free slot is also only used while the host has the memory for another VM, see section 4.
* **mem_reserve_mb**: Optional, Linux only: how much of the host's memory, in MiB, `sai-virt` leaves for everything else when it decides whether there's the memory for another VM.  Default 1/16 of the host's RAM, at least 1024.  See section 4.
* **spawn_spread**: Optional, seconds, default 10: how long a platform that already has VMs waits, for each VM the host is running, since it was last spawned for, before it's given another slot.  A platform with no VMs gets a free slot at once.  0 hands out slots as soon as there's demand.  See section 4.
* **bind**: The interface name, or address, to listen on for the builders in the VMs: the bridge of the libvirt network they're on, `virbr0` for libvirt's `default` network.  Without it, `sai-virt` warns, and listens on every interface.
* **port**: The port to listen on for the builders, default 8000.  The builders' `sai-power` url has to match.
* **servers**: Array of `sai-server` WebSocket endpoints to connect to.
* **state_dir**: Optional: where `sai-virt` keeps what it knows of its running VMs, so a `sai-virt` that's restarted carries on with them (see section 5).  It's created, readable only by `sai-virt`, if it isn't there.  Default `/dev/shm`, or on macOS `/Users/Shared/sai-virt`, where it also holds the VMs' disks, see section 6.
* **vz_helper**: macOS only, optional: the path of `sai-vz`, default where it's installed, see section 6.

The name `sai-virt` reports to `sai-server` as its power controller is the host's hostname.

### Platforms: `/etc/sai/virt/conf.d/*`

Each file in `/etc/sai/virt/conf.d/` describes one platform `sai-virt` can spawn VMs for, from one basis VM (setting one up is described in section 3).  `sai-virt` only spawns VMs for the platforms it has a file for here, and only reads them when it starts, so restart it after adding or changing one.  Eg `/etc/sai/virt/conf.d/rocky10`:

```json
{
        "name":         "linux-rocky10-x86_64",
        "platform":     "linux-rocky-10/x86_64-amd/gcc",
        "base_image":   "/var/lib/libvirt/images/rocky10-sai.qcow2",
        "overlay_size": "40G"
}
```

* **name**: The name of the basis VM's libvirt domain (see below).  The VMs spawned from it are named `sai-vm-<name>-<n>`.
* **platform**: The sai platform strings the VMs build for, as an array; each must match a platform `name` in the basis VM's sai-builder conf.  When the builder offers several platforms, list them all here, and `sai-virt` spawns VMs from this basis VM for tasks on any of them.  A single string is fine for just one platform.  If not given, `name` is used.

  Eg, for a basis VM whose builder offers two platforms:

```json
{
        "name":         "fedora44",
        "platform":     [ "linux-fedora44/x86_64-amd/gcc",
                          "linux-fedora44/x86_64-amd/llvm" ],
        "base_image":   "/var/lib/libvirt/images/Fedora-Server-Guest-Generic-44-1.7.x86_64.qcow2",
        "overlay_size": "40G"
}
```
* **base_image**: The basis VM's disk image.  This must be *exactly* the path in the `<source file='...'/>` of the basis domain's disk, see section 4.
* **overlay_size**: The size of the disk the spawned VMs see, eg `40G` (default `20G`).  It should be at least the virtual size of `base_image`.

---

## 3. Preparing a basis VM from a cloud image

Distros publish "cloud" qcow2 images (eg Rocky / Alma / Fedora "GenericCloud", Debian "genericcloud", Ubuntu "cloudimg") that boot straight into an installed system, so they make a good starting point.  Out of the box they have no user you can log in as and no password: they expect `cloud-init`, inside the image, to set those up at first boot from data the cloud provides.  `virt-install` can provide that data itself, so we let `cloud-init` create our user on the basis VM's first boot, and then switch it off for good.

Everything is done by the guest itself, so it works the same whether the image is for the virt host's CPU architecture or another one (eg an aarch64 image on an x86_64 host).  (Editing the image offline with `virt-customize` can't run commands like `useradd` in an image for a different architecture.)

The examples use Rocky 10 on a Rocky / Fedora virt host; adjust names and paths for other distros.

The steps are:

1. On the host: get the image and grow it (3.1), write the first-boot user-data (3.2) and define the basis VM (3.3).
2. Inside the basis VM: check it, and install and configure `sai-builder` (3.4), then shut it down (3.5).
3. On the host: add a conf.d file telling `sai-virt` about the basis VM, and restart `sai-virt` (3.6).  Until you do, `sai-virt` doesn't know the basis VM exists, and won't spawn anything for its platform.

### 3.1 Get the image and give it room

On the virt host, install `virt-install` and fetch the image:

```bash
sudo dnf install virt-install          # Debian / Ubuntu: apt install virtinst
cd /var/lib/libvirt/images
sudo curl -LO https://dl.rockylinux.org/pub/rocky/10/images/x86_64/Rocky-10-GenericCloud-Base.latest.x86_64.qcow2
sudo mv Rocky-10-GenericCloud-Base.latest.x86_64.qcow2 rocky10-sai.qcow2
```

Cloud images are small (typically ~10GB virtual).  Builds need more space, so grow the image's virtual disk now; `cloud-init` grows the root partition and filesystem into it on first boot.

```bash
sudo qemu-img resize rocky10-sai.qcow2 40G
```

### 3.2 Write the first-boot user-data

This `cloud-init` user-data creates your own admin user, with a password (for `virsh console`, when networking is broken), passwordless sudo and your ssh public key, and has `cloud-init` disable itself once it has done that:

```bash
U=andy
HASH=$(openssl passwd -6)       # prompts for the password, so it doesn't land in your shell history

cat > /tmp/sai-user-data <<EOF
#cloud-config
users:
  - name: $U
    shell: /bin/bash
    lock_passwd: false
    passwd: '$HASH'
    sudo: 'ALL=(ALL) NOPASSWD:ALL'
    ssh_authorized_keys:
      - $(cat ~/.ssh/id_ed25519.pub)
runcmd:
  - touch /etc/cloud/cloud-init.disabled
EOF
unset HASH
```

* **users**: Listing our user, without `default`, means the distro's usual cloud user (eg `rocky`) isn't created.  Only the password's hash is in the file.  Use `lock_passwd: true` and no `passwd` instead if you only want key-based ssh, but a password is what lets you in on `virsh console` when the network isn't working.
* **sudo**: works the same whatever the distro calls its admin group (`wheel`, `sudo`).  Root's password stays locked; you use sudo.
* **cloud-init.disabled**: after this first boot there's no cloud data any more, and `cloud-init` would spend time at every boot looking for some.  Our clones boot many times a day and should do the same thing every time.

### 3.3 Define the basis VM

The basis VM is an ordinary libvirt domain, named as in the platform's conf.d `name`.  Its CPU, RAM and devices are what every VM spawned from it gets.

```bash
sudo virt-install --name linux-rocky10-x86_64 --import \
        --disk path=/var/lib/libvirt/images/rocky10-sai.qcow2,format=qcow2,bus=virtio \
        --cloud-init user-data=/tmp/sai-user-data \
        --osinfo detect=on,require=off \
        --memory 8192 --vcpus 4 \
        --network network=default \
        --graphics none --noautoconsole
rm /tmp/sai-user-data
```

`virt-install` attaches the user-data on a small CD-ROM image for the first boot only, so the basis domain, and the VMs spawned from it, don't have it.

For an image of a different architecture, add eg `--arch aarch64`.  The virt host needs QEMU's emulator for that architecture (eg `qemu-system-aarch64`, which RHEL-family hosts don't ship), and with no hardware virtualization it runs much slower, as will the VMs spawned from it.

It boots the VM for the first time straight away.  Once `cloud-init` is done, find its address and log in with your key:

```bash
sudo virsh domifaddr linux-rocky10-x86_64
ssh andy@192.168.122.x
```

(or `sudo virsh console linux-rocky10-x86_64` with your password; `Ctrl-]` leaves it.)

### 3.4 First boot: check the image, install sai-builder

Check `cloud-init` finished cleanly and grew the root filesystem into the space added in 3.1:

```bash
cloud-init status --long
df -h /
```

#### Networking on Debian / Ubuntu images

Rocky / Alma / Fedora images use NetworkManager, which brings up DHCP on any wired interface without needing configuration, so nothing more is needed there.

On Debian and Ubuntu cloud images, `cloud-init` generated the network config on first boot, and it matches the NIC's MAC address.  Since each spawned VM gets a new MAC, replace it with a config that doesn't care about the MAC, eg for netplan-based images:

```bash
echo 'network: {version: 2, ethernets: {wired: {match: {name: "en*"}, dhcp4: true}}}' | \
        sudo tee /etc/netplan/90-sai.yaml
sudo chmod 600 /etc/netplan/90-sai.yaml
sudo rm /etc/netplan/50-cloud-init.yaml
```

#### sai-builder

Bring the image up to date and install your build dependencies, then build and install libwebsockets and `sai-builder` in the usual way.  Then create the `sai` user the builder runs as:

```bash
sudo useradd -m sai
```

The builder conf, `/etc/sai/builder/conf`, points the builder at `sai-virt` on the virt host's address on the libvirt network (192.168.122.1 for libvirt's `default` network) as its `sai-power`:

```json
{
        "perms":        "sai:nobody",
        "home":         "/home/sai",
        "host":         "rocky10-basis",
        "link-key":     "<the fleet link secret>",
        "sai-power":    "http://192.168.122.1:8000",

        "platforms": [
                {
                        "name":         "linux-rocky-10/x86_64-amd/gcc",
                        "instances":    1,
                        "servers": [ "wss://libwebsockets.org:4444/sai/builder" ]
                }
        ]
}
```

* **host**: Only a placeholder.  Every VM spawned from the image has the same conf, so at startup the builder asks `sai-virt` for `/whoami` at its `sai-power` url, and uses the name `sai-virt` knows that VM by, `sai-vm-<name>-<n>`.
* **sai-power**: `sai-virt`'s `bind` address and `port` from its conf.
* **link-key**: Since the image now contains the fleet secret, don't share the image, and keep the conf root-only (`sudo chmod 600 /etc/sai/builder/conf`).
* Don't add `power_controller`, `power-on` or `power-off` settings, see 3.7.

Install `/etc/systemd/system/sai-builder.service` like this.  Give it one of `-O` or `-E`, not both:

* **-O**: the VM builds one task, and is then destroyed.  Every task pays for a VM to be cloned and booted, 25s or more between one task ending and the next starting in its place.
* **-E**: the VM takes the first task it's offered, and from then on only tasks from that task's event, until none has come for 15s; then it's destroyed.  An event's tasks share VMs with each other, never with another event's, and the boot is paid for once per VM per event.

If both are given, `-O` is what happens, and the builder says so in its log.

Started with `-O` or `-E`, the builder does nothing until `sai-virt` has told it which VM it is: it doesn't connect to `sai-server` or take any task.  When you boot the basis VM yourself to maintain it, `sai-virt` doesn't know it, so its builder just keeps asking, with a warning in its log every minute or so, instead of building real tasks into the basis image.  `sudo systemctl stop sai-builder` quiets it.

So if `sai-server` shows the basis VM's builder connecting while you prepare it, the builder isn't running with `-O` / `-E`, or is too old to ask `/whoami`.  Fix that before going on: otherwise every VM spawned from it calls itself by the conf's `host`, `sai-virt` doesn't recognize any of them, and destroys each one after 5 minutes.

```ini
[Unit]
Description=Sai Builder
After=network-online.target
Wants=network-online.target

[Service]
ExecStart=/usr/local/bin/sai-builder -O

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable sai-builder
```

### 3.5 Shut it down, and leave it down

Booting the basis VM gave it a machine-id.  **Every time you finish with the basis VM**, after setting it up here and after any later maintenance, the last thing to do inside it is to leave `/etc/machine-id` existing but empty, and shut it down:

```bash
sudo rm -f /etc/machine-id ; sudo touch /etc/machine-id ; sudo shutdown -h now
```

Each spawned VM then generates its own machine-id at boot.  If the basis VM's is left in the image, every clone has the same one, and things derived from it collide.  In particular, the DHCP client id NetworkManager and `systemd-networkd` send is derived from it, and a DHCP server gives the same lease to every client that sends the same id, whatever their MAC.  So concurrent clones all get one IP address, and `sai-virt` can't tell them apart.  Their connections then break, eg, a long git fetch is reset, as the address moves from one to the other.  `sai-virt` logs an error naming the VMs when it sees one of its VMs come from an address another of them had, or two of them claim one address, and refuses a `/whoami` it can't answer for sure.

The file has to be there, though, just empty: if it's missing, systemd has nowhere to put the machine-id it generates early in boot, while the root filesystem is still read-only, so the clones boot with none.  NetworkManager and D-Bus need one, so the clones then don't bring up their network at all.

The basis VM must stay defined, and shut off.  Its disk is the read-only backing file of every running VM spawned from it; **booting the basis VM while any of those exist corrupts them**.  `sai-virt` won't spawn new VMs while the basis VM is running, but it can't protect ones that are already running.  To maintain the basis image, stop `sai-virt` first (it destroys its VMs as it exits), then boot the basis VM, make your changes, empty its machine-id and shut it down as above, and start `sai-virt` again.

### 3.6 Tell sai-virt about the basis VM

`sai-virt` only spawns VMs for platforms it has a file for in `/etc/sai/virt/conf.d/` (see section 2), and only reads those files when it starts.  Setting up the basis VM doesn't tell it anything.

On the host, get the basis VM's libvirt name, and the exact path of its disk:

```bash
sudo virsh list --all
sudo virsh dumpxml linux-rocky10-x86_64 | grep "source file"
```

Still on the host, create a file for it in `/etc/sai/virt/conf.d/`, eg `/etc/sai/virt/conf.d/rocky10`:

```json
{
        "name":         "linux-rocky10-x86_64",
        "platform":     "linux-rocky-10/x86_64-amd/gcc",
        "base_image":   "/var/lib/libvirt/images/rocky10-sai.qcow2",
        "overlay_size": "40G"
}
```

* **name**: the basis VM's name, exactly as `virsh list` shows it.
* **platform**: exactly the platform `name` in the basis VM's builder conf, or an array of them all if the builder offers several (see section 2).
* **base_image**: exactly the path from `source file='...'`.  If it differs at all, `sai-virt` refuses to spawn, and logs the paths the basis VM does have.
* **overlay_size**: at least the virtual size of the basis image (what you resized it to in 3.1).

Then on the host, restart `sai-virt` and check it took the file:

```bash
sudo systemctl restart sai-virt
journalctl -u sai-virt | grep -i platform
```

You want `Added platform linux-rocky10-x86_64 (base /var/lib/libvirt/images/rocky10-sai.qcow2)`; `Platform definition missing name or base_image` means the file wasn't understood.

To check it all works, have a task for that platform pending (eg, reset one for rebuild), with no other builder for that platform connected to `sai-server` to take it first, and on the host watch:

```bash
journalctl -u sai-virt -f
```

You should see `Picked platform ...`, `Spawning ephemeral VM sai-vm-...`, then `whoami from ...: sai-vm-...` once the builder inside has started.  To debug a spawned VM, it's on the same network and has your key, so you can find it with `sudo virsh list` and `sudo virsh domifaddr sai-vm-...` and ssh in, or use its console.

If instead you see `... left without ever having work, with tasks for ... still unmet, round 1: not spawning another for it for 30s`, the VM came up, its builder connected, and it asked to be destroyed without `sai-server` ever listing it as having a task, although tasks for its platform were still waiting: usually because the builder in the image refused what it was offered, which its log in the VM, or the task's log on `sai-server`, says why.  `sai-virt` waits twice as long before each further round of the platform's VMs that leaves like that, up to 15 minutes, rather than booting one after another into the same refusal, and spawns freely again once one of the platform's VMs is seen with work.  A VM that leaves empty because the work was cancelled, or another builder took it first, doesn't count.

### 3.7 Power settings in the basis VM's sai-builder conf

`sai-virt` owns the lifetime of the VMs it spawns, and the power of the host they run on.  When the builder in a spawned VM is idle, it asks `sai-virt`, at its `sai-power` url, for `/auto-power-off/<vm>`, and `sai-virt` destroys the VM.

So the basis VM's builder conf should **not** carry `power_controller`, `power-on` or `power-off` settings, such as `"power-off": { "type": "suspend" }` or the virt host's MAC for WOL.  Those would only be copies of the virt host's details repeated in every basis image.  A builder started with `-O` or `-E` ignores them (and warns that it is doing so): it never suspends, and it doesn't register with `sai-power`.

---

## 4. How a VM is spawned

`sai-virt` shares the host's `max_vms` slots out between the platforms that have tasks waiting: a free slot goes to the platform with the fewest VMs, and between platforms with as many, to the one spawned for longest ago, so platforms wanting VMs at the same time take slots in turn.  How many tasks a platform has waiting doesn't matter, only that it has some.

Demand doesn't all arrive at once though: `sai-server` may tell `sai-virt` about an event's fedora tasks a moment before its ubuntu and freebsd ones, and a VM, once it has a task, keeps its slot as long as its event has work for it.  So while a platform with no VMs gets a free slot at once, one that already has VMs waits `spawn_spread` seconds for each VM the host is running, since it was last spawned for, before it gets another: with the default 10s, on a host with 8 slots, a single platform's second VM follows its first after 10s, its fifth after another 40s, and its eighth after another 70s.  That gives the other platforms' demand a chance to turn up while there are still slots for it.  The VMs already booting take some of the platform's tasks, or, if their builders run several instances, all of them, so the wait often also saves spawning a VM that would have had nothing to do.

When `sai-virt` decides to spawn a VM for a platform:

1. It creates a qcow2 overlay, `/dev/shm/sai-vm-<name>-<n>.qcow2`, of `overlay_size`, with `base_image` as its read-only backing file, in a libvirt storage pool `sai_shm` it creates on `/dev/shm`.
2. It takes the basis domain's XML and changes the name to `sai-vm-<name>-<n>` and the disk source from `base_image` to the overlay.  The disk source is replaced by matching `file='<base_image>'` literally, so `base_image` in the conf must be the same path the basis domain uses.  If it isn't, eg because of a typo, `sai-virt` refuses to spawn the VM, which would otherwise boot writing to the basis image itself, and logs the disk paths the basis domain does have.  It also refuses while the basis domain is running.
3. It removes the UUID so libvirt generates a new one, and gives the NICs MACs made from the virt host's name, the VM's name and the NIC's number: locally administered, so they can't clash with real NICs, and the same each time that VM slot is spawned.  So to the network's DHCP server, `sai-vm-<name>-<n>` is a client it knows, which it gives its address straight back, instead of a new client every spawn that it has to find an address for and hold a lease for until it expires.
4. It boots the result as a transient domain.

When the builder inside asks for `/whoami`, `sai-virt` finds which of its VMs the request came from by asking libvirt which one has that address, from its DHCP leases, or else the host's ARP table, and replies with that VM's name.  It asks afresh for each `/whoami`, rather than going by the address it last saw each VM use, so a clone given an address another VM had is not taken for that VM.  It also only acts on a `/stay` or `/auto-power-off` that comes from the VM it names.  Nothing in this depends on the guest's architecture, firmware or OS.

The VM is destroyed, and its overlay deleted, when its builder asks for `/auto-power-off`, if it never contacts `sai-virt` within 5 minutes of starting, or if its builder stops polling `/stay` for 90s.  If `sai-virt` itself was stopped for a while, eg, the host was so short of memory it couldn't run it, its VMs' builders may have been polling all along with nobody listening: when it runs again, each VM that would have timed out gets another 90s from then to be heard from, instead of all of them being destroyed with the tasks in them.  A VM that asks for `/auto-power-off` without `sai-server` ever having listed its builder as having work, while tasks for its platform are still unmet, holds its platform back from being spawned for again: for 30s the first time, and twice as long for each round of its VMs that leaves like that, up to 15 minutes (see 3.6).  When `sai-virt` exits, eg, to be restarted after an update, it leaves its VMs running, since their builders may be in the middle of tasks.  When it starts, it carries on with any of its `sai-vm-<name>-<n>` domains that are running, for the platforms it has conf.d files for, as if it had spawned them, so the tasks in them aren't lost; those VMs get the same 5 minutes to contact it as a new one.  Any other `sai-vm-*` domain of its platforms, eg, one that's shut off or crashed, it destroys.

Since the overlays are on `/dev/shm`, everything the VMs write to disk is held in the virt host's RAM until the VM is destroyed.  `/dev/shm` is normally limited to half the RAM, and that's shared by all the running VMs, along with the RAM given to the VMs themselves, so size `max_vms`, the basis VM's memory and `overlay_size` together for what the host has.

### Memory

On Linux, a free slot isn't enough for `sai-virt` to spawn a VM: the host must also have the memory for it.  A VM doesn't take the RAM it's given when it starts, but as the guest touches it, and the guest's page cache gets round to all of it in the end; and its overlay grows as it writes.  So what the host has available when a VM is wanted isn't what it'll have once the VMs it already runs are in full swing, and the host can run out of memory well after they were spawned, see below.

So before spawning a VM, `sai-virt` adds up what its running VMs will still take: for each, the RAM its basis domain gives it that its qemu doesn't have yet, and how much more its overlay may grow, from the biggest overlay it has seen one of that platform's VMs have.  It only spawns if the host's `MemAvailable` covers that, the new VM's RAM and overlay, and `mem_reserve_mb` kept back for everything else on the host, eg, other VMs that aren't its own.  Otherwise the platform keeps its turn, and `sai-virt` tries again when one of its VMs goes, or every 15s; it logs once when it starts waiting for the memory, and once when there's the memory again.

The biggest overlay seen for each platform is kept in `state_dir` as `<name>.disk-peak`, so a restarted `sai-virt` still knows it.  Until it has seen a platform's VMs build something, it doesn't know how big their overlays get, and counts them as taking nothing.

If the host runs out of memory anyway, the kernel kills a process to get some back, usually the biggest, which on a virt host is a VM: perhaps one that isn't `sai-virt`'s, eg, a static builder sharing the host, which then stays down until somebody notices.  So on Linux, `sai-virt` sets the `oom_score_adj` of each of its VMs' qemu to 500, making them the kernel's first choice, ahead of the host's own processes and its other VMs.  A VM of `sai-virt`'s costs least to lose: `sai-virt` notices it's gone within 15s and destroys what's left of it, and `sai-server` retries the task that was in it.

## 5. One event to a VM

What an event builds in a VM is whatever was pushed.  A VM may build as many tasks as it likes from one event, and none from any other, so nothing an event's build leaves behind in a VM can reach another event's.

The builder's `-E` does that from inside the VM, but the builder runs as the same user as the build steps, so it's theirs to subvert.  What holds a VM to its event is `sai-server`, with `sai-virt`'s help, and neither is in the VM:

1. `sai-virt` gives each VM it spawns an id and a random token.  The id says which instance of the VM's name it is, since names are used again; the token is that instance's alone.  Both are kept in `<state_dir>/<vm>.token`, readable only by `sai-virt`, so a `sai-virt` that's restarted carries on with its running VMs, and are deleted with the VM.
2. When the builder in the VM starts, after `/whoami` has told it which VM it is and before it connects to anything else or runs any task, it asks `sai-virt` for `/token/<vm>`.  `sai-virt` answers only the VM itself, which it knows by the address the request comes from.
3. `sai-virt` tells `sai-server` its VMs, on its `/power` link: each one's name and id, and its token once its builder has asked for it.
4. The builder authenticates to `sai-server` with the token, in place of the fleet's `link-key`.  A link that came in on a VM's token may only register platforms under that VM's name.  And once a VM's builder has a token, nothing may register under that VM's name without it.
5. The first task `sai-server` gives the VM makes the VM that task's event's.  From then on it's offered tasks from that event only, whatever the plan would otherwise choose, and no idle tasks.  `sai-server` tells `sai-virt` which event each VM is for, by name and id, and `sai-virt` keeps that with the token and says it back, so a `sai-server` that's restarted still knows.
6. `sai-server` also tells `sai-virt` how many of each platform's unmet tasks are each event's.  A VM that's free but belongs to one event only counts against that event's unmet tasks, so `sai-virt` spawns for another event's tasks without waiting for it to leave.
7. When the VM is destroyed `sai-virt` stops listing it, its token is good for nothing, and `sai-server` gives a builder still holding it nothing more.  The next VM of the same name has another id and token, and no event.

**The fleet's `link-key` must not be in the image.**  A builder that has the `link-key` can be any builder, as every builder outside a VM is trusted to be, and a build step that reads it out of the builder's conf or its memory can connect as one.  So, to hold VMs to all this, take `link-key` out of the builder conf in the basis image: the builder then has only its VM's token.  While an image still has it, everything works as before, the VM's builder is still held to its event when it uses its token, and the hole is only that the key is there to be stolen.  Without `link-key` the VM's builder can't ship its own log to the fleet log, which also needs it.

Untrusted events, from notifications signed with one of `sai-server`'s `notification-keys-untrusted` (see "Trusted and untrusted notifications" in README.md), only build in VMs held to their event like this: a builder only counts as being in a VM when it came in on its VM's token.  One whose builder authenticated with `link-key` instead, eg, an older builder, is taken for a builder outside a VM, and isn't given an untrusted event's tasks.

Updating: `sai-server`, `sai-virt` and the builder in the images can be updated in any order.  An older `sai-server` ignores what `sai-virt` tells it about its VMs, and doesn't know tokens, so builders in VMs still need `link-key` until it's updated.  An older `sai-virt` has no `/token`, and the builder carries on with `link-key`.  An older builder never asks for its token, so `sai-virt` never tells `sai-server` of one, and the VM is taken for what it says it is.


## 6. macOS hosts: Virtualization.framework

On a Mac with Apple silicon, `sai-virt` runs macOS VMs with Apple's Virtualization.framework instead of libvirt.  Everything above about how VMs are given work, held to one event, identified, kept alive and destroyed is the same; what's different is how a basis VM is made and how a VM is run.

The framework can only be used from Objective-C or Swift, and a VM lives only as long as the process that started it.  So `sai-virt` runs each VM with a helper, `sai-vz`, built and installed alongside it on macOS, and leaves it running: as with libvirt, the VMs carry on if `sai-virt` is restarted, and the `sai-virt` after it takes them on again.  `sai-vz` is signed at build and at install with the `com.apple.security.virtualization` entitlement, without which the framework won't run a VM; an ad-hoc signature is enough, no developer account is needed.  `sai-vz` needs macOS 13 or later.

macOS lets a Mac run at most 2 macOS VMs at once, so `max_vms` is at most 2.  Each VM also needs the memory its basis VM is given, which, on a Mac with little RAM, makes 1 the practical limit.

### 6.1 Running sai-virt

Run `sai-virt` as an ordinary user, not root, from a LaunchAgent in that user's session, eg, with that user logged in automatically at boot, rather than as a LaunchDaemon: the framework is meant for apps in a user's session.  The conf is still read from `/etc/sai/virt/conf` and `/etc/sai/virt/conf.d/`, which that user has to be able to read, and nobody else, since the conf has the `link-key`.

`scripts/com.warmcat.sai-virt.plist` is a LaunchAgent for it: copy it to `~/Library/LaunchAgents/` of that user, and `launchctl load` it.  Each `sai-vz` is started in a session of its own, so that stopping `sai-virt` doesn't stop its VMs, and the plist sets `AbandonProcessGroup`, so launchd doesn't go looking for them either.

The VMs are on the framework's NAT network.  The Mac is `192.168.64.1` on it, on the bridge `bridge100`, which only exists while a VM is running: set `"bind": "bridge100"`, and `sai-virt` keeps trying to listen on it until it's there.  macOS's own DHCP server gives the VMs their addresses, and lists them in `/var/db/dhcpd_leases`, which is how `sai-virt` knows which VM a request comes from.  If the macOS application firewall is on, allow `sai-virt` incoming connections.

### 6.2 A basis VM

A basis VM is a directory, its "bundle", holding

|file|what it is|
|---|---|
|`disk.img`|its disk|
|`aux.img`|its macOS auxiliary storage, ie, its NVRAM|
|`hw-model`|the hardware model it was installed for|
|`machine-id`|its machine identifier|
|`config.json`|`{"cpus": 4, "memory_mb": 4096}`, which you can change|

Make one by installing macOS in it from a restore image (`.ipsw`).  `sai-vz ipsw-url` asks Apple where the newest one this Mac can run in a VM is, and prints its url, so you can download it with, eg, `curl`.  It's around 15GB.  Then install it:

```bash
mkdir -p ~/vms
curl -L -o ~/vms/restore.ipsw "$(sai-vz ipsw-url)"
sai-vz install ~/vms/macos-basis ~/vms/restore.ipsw \
        --disk-gb 80 --cpus 4 --memory-mb 4096
```

Give the VM memory with the host in mind: on an 8GB Mac, 4096 leaves the host the other half.

which takes a while, saying how far it got every 10s.  The disk is sparse: it only takes the space macOS and what you install use.  The bundle has to be on the same APFS volume as `state_dir`, see 6.3.

Then run it in a window, as the user `sai-virt` runs as, to set it up:

```bash
sai-vz run ~/vms/macos-basis
```

It needs a window because a newly installed macOS starts in Setup Assistant, which can only be gone through on its screen.  So run it in a GUI session on the Mac, at its console or over Screen Sharing: from an ssh session, it can't open one.  The VMs `sai-virt` spawns from the basis VM don't have a window, see 6.3.

Go through macOS's setup, making an admin user, then in the VM:

 - in System Settings, turn on Remote Login (ssh) if you want it, and make sure the VM never sleeps, eg, `sudo pmset -a sleep 0 displaysleep 0 disksleep 0`
 - install the Xcode command line tools, or Xcode, and whatever else your builds need
 - make the `sai` user, and build and install libwebsockets and sai, as for any macOS builder
 - set up `sai-builder` as in 3.4, with its conf, `/etc/sai/builder/conf`, like this, only readable by root:

```json
{
        "perms":        "sai:nobody",
        "home":         "/Users/sai",
        "host":         "macos-basis",
        "sai-power":    "http://192.168.64.1:8000",

        "platforms": [
                {
                        "name":         "macos-sequoia/aarch64-apple-m1/llvm",
                        "instances":    1,
                        "servers": [ "wss://libwebsockets.org:4444/sai/builder" ]
                }
        ]
}
```

   `host` is only a placeholder, as in 3.4; `sai-power` is the Mac on the VMs' network, with the `port` in `sai-virt`'s conf; and there's **no `link-key`**, see section 5.  The platforms are the ones the VMs offer, and have to be the conf.d file's, see 6.3.

 - start `sai-builder` at boot with launchd, `scripts/com.warmcat.sai-builder.plist` copied to `/Library/LaunchDaemons/` and `sudo launchctl load`ed, with `-E` or `-O` (see 3.4) added after `sai-builder` in its `ProgramArguments`:

```xml
    <key>ProgramArguments</key>
    <array>
        <string>/usr/local/bin/sai-builder</string>
        <string>-E</string>
    </array>
```

   A macOS VM is slow to boot, so `-E`, which boots once for each event rather than for each task, is usually better.

Shut macOS down from inside when you're done.  Closing the window asks the guest to shut down, as the power button would.

While `sai-vz run` has the basis VM, it holds the bundle's `lock`, and `sai-virt` won't spawn VMs from it.  Unlike with libvirt, VMs that are already running are safe: each VM's disk is its own copy, see 6.3.

### 6.3 How a VM is spawned on macOS

The conf.d file for the platform is as in section 2, with `base_image` the basis VM's bundle directory; `overlay_size` isn't used.  Eg, `/etc/sai/virt/conf.d/macos`:

```json
{
        "name":         "macos-15",
        "platform":     "macos-sequoia/aarch64-apple-m1/llvm",
        "base_image":   "/Users/sai/vms/macos-basis"
}
```

To spawn `sai-vm-<name>-<n>`, `sai-virt` copies the bundle to `<state_dir>/sai-vm-<name>-<n>/` with `clonefile()`: on APFS that takes no time and no space, the VM's files sharing the basis VM's blocks until the VM writes them, so the VM's disk only takes what it changes.  `clonefile()` only works within one volume, so `state_dir` has to be on the basis bundles' APFS volume.  The VM's NIC gets a MAC made the same way as for libvirt, see section 4.

It then starts `sai-vz boot` on the copy, which runs the VM without a window.  Its disk writes aren't flushed to the Mac's disk, since nothing of the VM is kept.  `sai-vz` holds `lock` in the VM's directory for as long as it runs, the lock taken by `sai-virt` before `sai-vz` starts and handed to it.  That the lock is held is how `sai-virt`, or the `sai-virt` after it, knows the VM runs.  What `sai-vz` says goes in `sai-vz.log` there, and when a VM stops without `sai-virt` stopping it, `sai-virt` logs the end of it.

To destroy the VM, `sai-virt` sends `sai-vz` SIGTERM, which stops the VM, and if it hasn't gone a second later, kills it, which takes the VM with it.  Then it deletes the VM's directory.

### 6.4 Moving a Mac's builder into VMs

A Mac that runs `sai-builder` itself, as a static builder, can build in VMs instead, offering the same platforms.

1. Make the basis VM as in 6.2, its builder conf's `platforms` the same as the Mac's own builder's in its `/etc/sai/builder/conf`, so the VMs are given the same tasks.
2. On the Mac, give `sai-virt` its global conf, `/etc/sai/virt/conf`, readable only by the user it runs as, since it has the `link-key`.  `max_vms` is 1 on a Mac with little RAM, see above:

```json
{
        "link-key":     "<the fleet link secret>",
        "max_vms":      1,
        "bind":         "bridge100",
        "port":         8000,

        "servers": [
                {
                        "url": "wss://libwebsockets.org:4444/sai/power"
                }
        ]
}
```

3. Add the platform's conf.d file as in 6.3, and start `sai-virt` as in 6.1.  With a task for the platform waiting, its log shows `Picked platform ...`, the VM's log is in `<state_dir>/sai-vm-<name>-0/sai-vz.log`, and `sai-vm-<name>-0` turns up in sai-web's builder list.
4. Stop the Mac's own `sai-builder`, `sudo launchctl unload -w /Library/LaunchDaemons/com.warmcat.sai-builder.plist`, the `-w` stopping it starting at boot too.  Until then, the two share the platform's trusted tasks; untrusted events' tasks only go to the VMs anyway.
5. Once the Mac's own builder shows as offline in sai-web, remove it there with its context menu's "Delete Builder".
