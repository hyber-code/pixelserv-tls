# Replacing the CA certificate

The statistics page shows "CA valid for another N days". That is the CA you install on your devices. To replace an old, shorter-lived CA with a new 5-year one, run ONE command on the machine (or Proxmox container) that runs pixelserv-tls:

    cd pixelserv-tls                      # the folder you installed from
    sudo bash deploy/new-ca.sh            # new CA, 5 years (1825 days)

Installed with the Proxmox script (`deploy/proxmox-deploy.sh`)? There is no git folder in the container. Run the latest Proxmox script once (it upgrades and copies the source to `/opt/pixelserv-tls/src-<date-time>/`), then on the Proxmox host:

    pct exec CTID -- bash -c 'bash "$(ls -d /opt/pixelserv-tls/src-* | tail -1)/deploy/new-ca.sh"'

Other lifetime: `sudo DAYS=3650 bash deploy/new-ca.sh`. Other folder: `sudo CERT_DIR=/path bash deploy/new-ca.sh`. Docker: run it on the host in the folder you mount (`CERT_DIR=./certs`; the container name defaults to `pixelserv-tls`, change with `CONTAINER=name`).

It stops the service, moves the old CA and all old certificates into `old-ca-<date-time>/` (nothing is deleted), creates the new CA, starts the service and tests an HTTPS request. Statistics, the device list and the ignore list are kept. Certificates for each site are made again automatically at the first request.

**Then, on every device:** install the new `ca.crt` as a trusted root (take it from `https://<server-ip>:4443/ca.crt`) and remove the old pixelserv-tls CA (the new one has today's date in its name, so you can tell them apart). Until you do, HTTPS shows a certificate error on that device, and the Devices table will list it. To go back: stop the service, move the files from `old-ca-<date-time>/` back, start it.

Without the script, by hand (certificate folder `/var/lib/pixelserv`, systemd):

    systemctl stop pixelserv-tls
    cd /var/lib/pixelserv && mkdir old-ca
    find . -maxdepth 1 -type f ! -name stats.dat ! -name clients.dat ! -name clients.ignore ! -name domains.list ! -name oui.txt ! -name prefetch -exec mv {} old-ca/ \;
    openssl req -x509 -newkey rsa:2048 -nodes -days 1825 -keyout ca.key -out ca.crt -subj "/CN=pixelserv-tls CA $(date +%Y-%m-%d)"
    chown pixelserv:pixelserv ca.key ca.crt && chmod 600 ca.key
    systemctl start pixelserv-tls

**Why only the CA gets 5 years, not each site certificate:** devices trust the CA, so its lifetime is what you see and what costs work when it runs out. Site certificates (398 days) are made and renewed by the program by itself, with nothing to do on any device. Making them longer would break iPhones, iPads and Macs, which reject a server certificate valid for more than 825 days even from your own CA. The installers already create a 10-year CA for new installs.
