# pixelserv-tls

A tiny web server that answers blocked advert and tracker requests with "nothing": a 1x1 pixel, an empty script or an empty page. It works next to a DNS blocker such as Pi-hole, AdGuard Home or dnsmasq, so blocked requests end at once instead of waiting for a time-out.

This is an updated version of [kvic-z/pixelserv-tls](https://github.com/kvic-z/pixelserv-tls) 2.4, which has had no updates since 2021. Current version: **2.6.9**.

> ### Please read before you use it
>
> - **Use it at your own risk.** It is shared as it is, with no warranty of any kind. The authors are not liable for any problem or loss that comes from using it.
> - **Finished and archived.** This repository is read-only and gets no updates, also no security updates.
> - **No support and no requests.** Questions, bug reports, feature requests and pull requests are not answered. You are free to copy it and change it yourself under the licence.
> - **For private home networks only.** Never make its ports reachable from the internet.
> - **It creates its own certificate authority (CA).** Anyone who gets your `ca.key` can pretend to be any website to every device that trusts your `ca.crt`. Keep `ca.key` private, and install `ca.crt` only on devices that you own.
> - This is a personal, modified version. It is not connected to or endorsed by the original author, so please do not report its problems to them.

## What it does

- Answers HTTP and HTTPS requests for blocked hosts, on IPv4 and IPv6
- Makes the certificate for each blocked host by itself, during the first connection
- Sends the right empty reply for images, scripts, styles, JSON and pages
- Shows a statistics page, including which devices do not trust your CA yet
- Stays small: one C program, with OpenSSL as its only library

## What is different from the original 2.4

- Builds with OpenSSL 3 (1.1.1 is the minimum)
- TLS 1.2 and 1.3 only, with ECDSA certificates valid for 398 days
- The first HTTPS request to a new host works
- A slow client can no longer hold up everyone else
- IPv6 support
- Many security and crash fixes
- New statistics page with a device list, and statistics that survive a restart
- Installer, systemd service, Docker file, Debian package and a Proxmox script

The full list is in the [ChangeLog](ChangeLog).

## Before you install

- Ports **80** and **443** must be free on the machine. Pi-hole's own web page uses them too, see [Pi-hole on the same machine](#pi-hole-on-the-same-machine).
- Port **4443** is used for the statistics page.
- Give the machine a fixed IP address.

## Install

Choose one way.

### Raspberry Pi, Debian or Ubuntu

```sh
sudo apt-get install -y git
git clone https://github.com/hyber-code/pixelserv-tls
cd pixelserv-tls
sudo bash deploy/install.sh
```

The script builds the program, creates a `pixelserv` user, creates a CA if you do not have one, and starts a systemd service. Your files are in `/var/lib/pixelserv`.

### Docker

```sh
git clone https://github.com/hyber-code/pixelserv-tls
cd pixelserv-tls
mkdir -p certs
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
  -keyout certs/ca.key -out certs/ca.crt -subj "/CN=pixelserv-tls CA"
sudo chown -R 65534:65534 certs
sudo chmod 600 certs/ca.key
sudo docker compose -f deploy/docker-compose.yml up -d --build
```

The container runs as user 65534 (`nobody`), so that user must own the `certs` folder.

### Proxmox container

`deploy/proxmox-deploy.sh` installs or upgrades it inside one of your containers. Run it on the Proxmox host. It takes a snapshot and a backup first. See [deploy/PROXMOX.md](deploy/PROXMOX.md).

### Build it yourself

```sh
sudo apt-get install -y build-essential autoconf automake libssl-dev
autoreconf -i && ./configure && make
```

More detail is in [deploy/README.md](deploy/README.md).

## Set it up

1. **Point your DNS blocker at it.** Blocked domains must be answered with the IP address of the machine that runs pixelserv-tls. In Pi-hole this is the blocking mode with a custom IP address. If your network uses IPv6, set the IPv6 address too.
2. **Trust the CA on your devices.** Open `https://<ip>:4443/ca.crt` on the device and install the file as a trusted root certificate. Without this step blocking still works, but HTTPS requests end with a certificate error.

TVs, consoles and many phone apps never accept a certificate that you add yourself. That is normal.

## Check that it works

Replace `IP` with the address of your machine:

```sh
curl -i http://IP/generate_204        # expect: HTTP/1.1 204 No Content
curl -i --cacert ca.crt --resolve test.example.com:443:IP https://test.example.com/
```

Then open the statistics page: `https://IP:4443/servstats`. [About the statistics page](docs/statistics.md).

## Pi-hole on the same machine

Only one program can use ports 80 and 443. Either move Pi-hole's web page to other ports (Pi-hole 6: the `webserver.port` setting), or run pixelserv-tls on another machine or container.

## Upgrade from an older version

This repository gets no new versions. To replace an older pixelserv-tls with this one:

```sh
git clone https://github.com/hyber-code/pixelserv-tls
cd pixelserv-tls
sudo bash deploy/install.sh
```

With Docker, use the same `certs` folder and run the `docker compose` command from above. Your CA, certificates and statistics are kept, so there is nothing to redo on your devices.

If you come from the original version:

- The statistics page has moved to port 4443.
- Devices that only know TLS 1.1 or older are no longer served.
- The program does not start if the user given with `-u` does not exist.

To change to a new CA, see [Replacing the CA certificate](docs/replace-ca.md).

## Common options

```
pixelserv-tls -f -z /path/to/certificates -A 4443
```

| Option | Meaning |
|---|---|
| `-f` | Stay in the foreground |
| `-z DIR` | Certificate folder, with `ca.crt` and `ca.key` |
| `-A PORT` | Port for the statistics page. Without it the page is open on ports 80 and 443 |
| `-u USER` | User to run as after start |
| `-l LEVEL` | Log level. 1 is the default, 4 logs every request |
| `-L FILE` | DHCP lease file, used for device names |

All options are in the [man page](pixelserv-tls.1).

## Problems

| What you see | What to do |
|---|---|
| `Address already in use` | Another program uses port 80 or 443. Find it with `sudo ss -ltnp` |
| HTTPS never works | The service user must be able to write to the certificate folder |
| "ca.key does not belong to ca.crt" | The two files are not a pair. Put the matching ones in the folder |
| Certificate warning on one device | `ca.crt` is not installed as a trusted root there |

Logs: `journalctl -u pixelserv-tls -e`, or `docker logs pixelserv-tls`.

## Remove it

First set your DNS blocker back to its normal blocking mode, and remove the CA certificate from your devices. Then:

```sh
sudo systemctl disable --now pixelserv-tls
sudo rm /etc/systemd/system/pixelserv-tls.service /usr/local/bin/pixelserv-tls
sudo rm -r /var/lib/pixelserv        # also deletes your CA
```

## Credits and licence

The original work is by mstombs, HunterZ and [kvic-z](https://github.com/kvic-z/pixelserv-tls), with help from their contributors. All credit for the idea and the base goes to them.

Licensed under the [GNU LGPL 3.0](LICENSE), the same as the original. The LGPL adds to the [GNU GPL 3.0](LICENSE.GPL-3), so that text is included too. The program comes with **no warranty**, as the licence says.
