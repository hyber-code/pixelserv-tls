# Install or upgrade pixelserv-tls in a Proxmox container with one command

> **In plain words:** port **4443** is where you look at the statistics page; it is not the ad-blocking port (that is 80 and 443). The CA key the program creates is **not encrypted**, so no passphrase is asked. Only if you supply your own encrypted `ca.key` do you put its passphrase in `ca.key.passphrase` in the certificate folder.

`deploy/proxmox-deploy.sh` is ONE file. It carries the program source inside it, so it needs no
extra download. Run it on the **Proxmox host** as root:

    scp proxmox-deploy.sh root@PROXMOX-IP:/root/
    ssh root@PROXMOX-IP
    chmod +x /root/proxmox-deploy.sh && /root/proxmox-deploy.sh

(or copy the file with WinSCP/the Proxmox web shell: it only has to end up in `/root`).

What it does, in order (you answer the container ID and a few yes/no questions):

1. lists your containers (`pct list`), you pick one;
2. checks that it exists and runs, has enough disk, and finds the IP, OS, service name, options and
   version by itself; no app found = fresh install, app found = upgrade (systemd service, Docker
   container or a process started by hand);
3. prints the **rollback commands**, takes a **Proxmox snapshot** and a **file backup** (CA, certificates,
   statistics, service file, program) inside the container;
4. builds the new version in the container while the old one keeps running, runs the built-in unit checks;
5. stops the old one (so it saves its statistics), installs the new one with the right owner and
   permissions, writes the systemd unit and starts it (if the container cannot do systemd sandboxing it
   falls back to a plain unit by itself);
6. runs a full diagnosis: service, user, ports, logs, version, real HTTP and HTTPS requests (a new host
   must work on the first try), statistics page, statistics saved and **not reset**, permissions, DNS and
   network, and the same from the Proxmox host; every check is PASS or FAIL;
7. pauses with a step-by-step guide for anything only you can do (trusting the CA on a device,
   pointing Pi-hole at the container, looking at the statistics page);
8. prints a summary: what changed, old and new version, PASS/FAIL, log path, rollback commands.

If any step or check fails it stops, shows what failed and offers the rollback. It never asks for a
password, token or key. The only secret that can matter is the passphrase of an encrypted `ca.key`: it is
read from `ca.key.passphrase` in the certificate folder, and the script tells you if it is missing.

**Log file:** everything is saved to `/root/pixelserv-tls-deploy-<date-time>.txt`. It contains IP addresses and container names, no passwords.

**Rollback by hand** (the script prints these with your numbers):

    pct shutdown CTID --timeout 30 || pct stop CTID; pct rollback CTID pixelserv-pre-<date-time>; pct start CTID   # whole container
    pct exec CTID -- bash /root/pixelserv-backup-<date-time>/restore.sh                                            # only the app

When you are happy after a few days: `pct delsnapshot CTID pixelserv-pre-<date-time>`.

Do not post `ca.key` or `ca.key.passphrase` anywhere. The log does not contain them.

To rebuild the script after changing the code: `tools/build-proxmox-deploy.sh` (writes `deploy/proxmox-deploy.sh`).
