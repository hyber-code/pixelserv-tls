#!/bin/bash
# Runs INSIDE the LXC container. Started by proxmox-deploy.sh with pct exec; do not run it by hand.
# usage: pixelserv-ct.sh detect|backup|deps|build|switch|diagnose
# Output lines starting with CHANGED| / RESULT| / NOTE| / ERROR| are read by the host script.
set -u
export LC_ALL=C DEBIAN_FRONTEND=noninteractive
ENVF=/root/.pixelserv-deploy.env
[ -f "$ENVF" ] && . "$ENVF"
STEP=${1:-}

say()     { printf '%s\n' "$*"; }
note()    { printf 'NOTE|%s\n' "$*"; }
changed() { printf 'CHANGED|%s\n' "$*"; }
result()  { printf 'RESULT|%s|%s|%s\n' "$1" "$2" "$3"; }
die()     { printf 'ERROR|%s\n' "$*"; exit 1; }
have()    { command -v "$1" >/dev/null 2>&1; }
setv() {  # keep KEY=VALUE for the next steps
  local k=$1 v=$2 q="'" esc
  esc=${v//"$q"/"$q\\$q$q"}
  { grep -v "^$k=" "$ENVF" 2>/dev/null || true; printf '%s=%s%s%s\n' "$k" "$q" "$esc" "$q"; } > "$ENVF.tmp"
  mv "$ENVF.tmp" "$ENVF"; chmod 600 "$ENVF"; printf -v "$k" '%s' "$v"
}
opt_of() {  # opt_of "args" -z   -> the word after -z
  local w prev=
  for w in $1; do [ "$prev" = "$2" ] && { printf '%s' "$w"; return; }; prev=$w; done
}
has_opt() { case " $1 " in *" $2 "*) return 0 ;; esac; return 1; }
version_of() { "$@" -h 2>&1 | grep -o -m1 'pixelserv-tls [0-9][0-9A-Za-z._-]*' | head -1 | cut -d' ' -f2; }
listening() {  # listening PORT -> 0 when something listens on that TCP port
  if have ss; then ss -ltn 2>/dev/null | awk '{print $4}' | grep -Eq "[:.]$1\$"
  else printf '%04X' "$1" | { read -r h; awk -v h=":$h" '$2 ~ h"$" && $4=="0A"' /proc/net/tcp /proc/net/tcp6 2>/dev/null | grep -q .; }; fi
}
wait_listening() {  # wait_listening PORT SECONDS
  local i; for ((i = 0; i < $2; i++)); do listening "$1" && return 0; sleep 1; done; return 1
}
stats_req() {  # request counter from the text statistics, trying the ports of the options
  local a=$1 p url n
  for p in $(opt_of "$a" -A) $(opt_of "$a" -k) 443 4443; do
    [ -n "$p" ] || continue
    n=$(curl -sk -m 5 "https://127.0.0.1:$p/servstats.txt" 2>/dev/null | tail -1 | grep -o '[0-9]* req' | head -1 | cut -d' ' -f1)
    [ -n "$n" ] && { printf '%s' "$n"; return; }
  done
  for p in $(opt_of "$a" -p) 80; do
    [ -n "$p" ] || continue
    n=$(curl -s -m 5 "http://127.0.0.1:$p/servstats.txt" 2>/dev/null | tail -1 | grep -o '[0-9]* req' | head -1 | cut -d' ' -f1)
    [ -n "$n" ] && { printf '%s' "$n"; return; }
  done
}

# ====================================================================== detect
step_detect() {
  . /etc/os-release 2>/dev/null || true
  setv OS_NAME "${PRETTY_NAME:-unknown}"
  setv OS_ID "${ID:-unknown}"
  local ip
  ip=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | head -1); ip=${ip%%/*}
  [ -n "$ip" ] || ip=$(hostname -I 2>/dev/null | awk '{print $1}')
  setv CT_IP "${ip:-127.0.0.1}"
  if have apt-get; then setv PKG apt; elif have dnf; then setv PKG dnf; elif have apk; then setv PKG apk; else setv PKG none; fi
  if [ -d /run/systemd/system ]; then setv HAS_SYSTEMD 1; else setv HAS_SYSTEMD 0; fi
  if have docker && docker info >/dev/null 2>&1; then setv HAS_DOCKER 1; else setv HAS_DOCKER 0; fi
  setv FREE_MB "$(df -Pm / | awk 'NR==2{print $4}')"
  say "OS: ${OS_NAME}   IP: ${CT_IP}   packages: ${PKG}   systemd: ${HAS_SYSTEMD}   docker: ${HAS_DOCKER}   free: ${FREE_MB} MB"

  local unit= dname= pid= p mode=none running=0 unit_active=0 docker_running=0
  if [ "$HAS_SYSTEMD" = 1 ]; then
    for p in pixelserv-tls pixelserv; do
      systemctl cat "$p.service" >/dev/null 2>&1 && { unit=$p; break; }
    done
  fi
  if [ "$HAS_DOCKER" = 1 ]; then
    dname=$(docker ps -a --format '{{.Names}} {{.Image}}' 2>/dev/null | awk 'tolower($0) ~ /pixelserv/ {print $1; exit}')
  fi
  for p in $(pgrep -x pixelserv-tls 2>/dev/null); do
    grep -q docker "/proc/$p/cgroup" 2>/dev/null && continue
    pid=$p; break
  done
  [ -n "$unit" ] && systemctl is-active --quiet "$unit.service" 2>/dev/null && unit_active=1
  [ -n "$dname" ] && [ "$(docker inspect -f '{{.State.Running}}' "$dname" 2>/dev/null)" = true ] && docker_running=1
  if [ -n "$unit" ] && { [ $unit_active = 1 ] || [ -z "$dname" ] || [ $docker_running = 0 ]; }; then mode=native; running=$unit_active
  elif [ -n "$dname" ]; then mode=docker; running=$docker_running
  elif [ -n "$pid" ]; then mode=process; running=1
  fi
  setv MODE "$mode"; setv RUNNING "$running"
  setv UNIT "$unit"; setv DOCKER_NAME "$dname"; setv OLD_PID "$pid"
  [ "$mode" = native ] && setv SERVICE_NAME "$unit"
  [ "$mode" = docker ] && setv SERVICE_NAME "$dname"
  [ "$mode" = process ] && setv SERVICE_NAME "pid $pid"
  [ "$mode" = none ] && setv SERVICE_NAME ""

  local bin= args= user= dir= image= raw envfile
  case "$mode" in
    native)
      raw=$(systemctl cat "$unit.service" 2>/dev/null | sed -n 's/^ExecStart=//p' | head -1)
      envfile=$(systemctl cat "$unit.service" 2>/dev/null | sed -n 's/^EnvironmentFile=-\{0,1\}//p' | head -1)
      if [ -n "$envfile" ] && [ -f "$envfile" ]; then
        local opts; opts=$( . "$envfile" 2>/dev/null; printf '%s' "${PIXELSERV_OPTS:-}" )
        raw=${raw//\$PIXELSERV_OPTS/$opts}; raw=${raw//\$\{PIXELSERV_OPTS\}/$opts}
      fi
      raw=${raw#[-@+!:]}
      bin=${raw%% *}; args=${raw#"$bin"}; args=${args# }
      user=$(systemctl show -p User --value "$unit.service" 2>/dev/null)
      setv UNIT_FILE "$(systemctl show -p FragmentPath --value "$unit.service" 2>/dev/null)"
      setv UNIT_ENABLED "$(systemctl is-enabled "$unit.service" 2>/dev/null || echo disabled)" ;;
    process)
      raw=$(tr '\0' ' ' < "/proc/$pid/cmdline"); bin=$(readlink -f "/proc/$pid/exe" 2>/dev/null)
      args=${raw#* }; args=${args% }; user=$(ps -o user= -p "$pid" 2>/dev/null | tr -d ' ') ;;
    docker)
      args=$(docker inspect -f '{{range .Config.Cmd}}{{.}} {{end}}' "$dname" 2>/dev/null); args=${args% }
      image=$(docker inspect -f '{{.Config.Image}}' "$dname" 2>/dev/null)
      bin=docker ;;
  esac
  [ -n "$(opt_of "$args" -u)" ] && user=$(opt_of "$args" -u)
  dir=$(opt_of "$args" -z)
  if [ "$mode" = docker ]; then
    local indir=${dir:-/var/cache/pixelserv}
    dir=$(docker inspect -f '{{range .Mounts}}{{.Source}}|{{.Destination}}{{"\n"}}{{end}}' "$dname" 2>/dev/null | awk -F'|' -v d="$indir" '$2==d {print $1; exit}')
    setv CERT_DIR_IN "$indir"
  else
    [ -n "$dir" ] || dir=/var/cache/pixelserv
  fi
  [ "$mode" = none ] && dir=/var/lib/pixelserv
  setv BIN "$bin"; setv ARGS "$args"; setv OLD_USER "$user"; setv CERT_DIR "$dir"; setv IMAGE "$image"

  local ver=
  case "$mode" in
    native|process) [ -x "$bin" ] && ver=$(version_of "$bin") ;;
    docker) ver=$(docker exec "$dname" pixelserv-tls -h 2>&1 | grep -o -m1 'pixelserv-tls [0-9][0-9A-Za-z._-]*' | cut -d' ' -f2)
            [ -n "$ver" ] || ver=$(docker run --rm --entrypoint pixelserv-tls "$image" -h 2>&1 | grep -o -m1 'pixelserv-tls [0-9][0-9A-Za-z._-]*' | cut -d' ' -f2) ;;
  esac
  setv OLD_VERSION "$ver"
  if [ "$running" = 1 ]; then
    have curl && setv BEFORE_REQ "$(stats_req "$args")" || setv BEFORE_REQ ""
  fi
  say "Existing app: mode=${mode} service='${SERVICE_NAME:-}' version='${ver}' folder='${dir}' user='${user}'"
  say "Options: ${args}"
  [ -n "${BEFORE_REQ:-}" ] && say "Requests counted so far: ${BEFORE_REQ}"
  return 0
}

# ====================================================================== backup
step_backup() {
  local d=/root/pixelserv-backup-$TS
  mkdir -p "$d" && chmod 700 "$d" || die "cannot create $d"
  if [ "${MODE}" != none ]; then
    if [ -d "${CERT_DIR:-}" ]; then
      tar -czf "$d/certdir.tar.gz" -C "$(dirname "$CERT_DIR")" "$(basename "$CERT_DIR")" || die "cannot back up $CERT_DIR"
      tar -tzf "$d/certdir.tar.gz" >/dev/null || die "the backup of $CERT_DIR is not readable"
      say "Backed up $CERT_DIR ($(du -sh "$CERT_DIR" | cut -f1)) -> $d/certdir.tar.gz"
    else
      note "No data folder found at '${CERT_DIR:-}': nothing to back up there (HTTP-only setup?)"
    fi
    case "$MODE" in
      native)
        [ -f "${UNIT_FILE:-}" ] && cp -p "$UNIT_FILE" "$d/unit.orig"
        systemctl cat "$UNIT.service" > "$d/unit.cat.txt" 2>&1
        [ -f /etc/default/pixelserv-tls ] && cp -p /etc/default/pixelserv-tls "$d/default.pixelserv-tls"
        [ -x "${BIN:-}" ] && cp -p "$BIN" "$d/bin.pixelserv-tls" ;;
      process)
        [ -x "${BIN:-}" ] && cp -p "$BIN" "$d/bin.pixelserv-tls" ;;
      docker)
        docker inspect "$DOCKER_NAME" > "$d/docker-inspect.json" 2>&1
        docker image inspect "$IMAGE" > "$d/docker-image-inspect.json" 2>&1 ;;
    esac
    [ -f "${CERT_DIR:-}/ca.crt" ] || note "There is no ca.crt in ${CERT_DIR:-}: HTTPS cannot work until one exists."
  else
    say "Fresh install: nothing to back up."
  fi
  cp "$ENVF" "$d/state.env"
  cat > "$d/restore.sh" <<'RESTORE_EOF'
#!/bin/bash
# Puts the app back the way it was before the deploy. Safe to run more than once.
D=$(cd "$(dirname "$0")" && pwd); . "$D/state.env"
echo "Restoring pixelserv-tls from $D (it was: $MODE)"
rm -f /etc/systemd/system/pixelserv-tls.service.d/pixelserv-lite.conf
case "$MODE" in
  none)
    systemctl stop pixelserv-tls.service 2>/dev/null; systemctl disable pixelserv-tls.service 2>/dev/null
    rm -f /etc/systemd/system/pixelserv-tls.service /usr/local/bin/pixelserv-tls; systemctl daemon-reload 2>/dev/null
    echo "Removed the new service and program. The folder with the CA was kept: $CERT_DIR" ;;
  native|process)
    systemctl stop pixelserv-tls.service 2>/dev/null; systemctl disable pixelserv-tls.service 2>/dev/null
    if [ -f "$D/certdir.tar.gz" ]; then
      [ -d "$CERT_DIR" ] && mv "$CERT_DIR" "${CERT_DIR}.after-deploy-$TS"
      tar -xzf "$D/certdir.tar.gz" -C "$(dirname "$CERT_DIR")" && echo "Restored $CERT_DIR (the newer one is in ${CERT_DIR}.after-deploy-$TS)"
    fi
    [ -f "$D/bin.pixelserv-tls" ] && install -m 0755 "$D/bin.pixelserv-tls" "$BIN" && echo "Restored $BIN"
    rm -f /etc/systemd/system/pixelserv-tls.service
    [ -f "$D/unit.orig" ] && [ -n "$UNIT_FILE" ] && cp -p "$D/unit.orig" "$UNIT_FILE"
    systemctl daemon-reload 2>/dev/null
    if [ "$MODE" = native ]; then
      [ "$UNIT_ENABLED" = enabled ] && systemctl enable "$UNIT.service" 2>/dev/null
      [ "$RUNNING" = 1 ] && systemctl start "$UNIT.service" && echo "Started $UNIT.service again"
    elif [ "$RUNNING" = 1 ]; then
      ( setsid nohup $BIN $ARGS >/dev/null 2>&1 & ); echo "Started the old process again: $BIN $ARGS"
    fi ;;
  docker)
    docker rm -f "$DOCKER_NAME" >/dev/null 2>&1
    if docker inspect "$DOCKER_NAME-old-$TS" >/dev/null 2>&1; then
      docker rename "$DOCKER_NAME-old-$TS" "$DOCKER_NAME" && docker start "$DOCKER_NAME" && echo "Old container $DOCKER_NAME is running again"
    else echo "The old container is gone; recreate it from $D/docker-inspect.json"; fi
    if [ -f "$D/certdir.tar.gz" ]; then
      mv "$CERT_DIR" "${CERT_DIR}.after-deploy-$TS" && tar -xzf "$D/certdir.tar.gz" -C "$(dirname "$CERT_DIR")" && echo "Restored $CERT_DIR"
    fi ;;
esac
echo "Restore finished."
RESTORE_EOF
  chmod 700 "$d/restore.sh"
  say "Backup folder: $d   (restore with: bash $d/restore.sh)"
  ls -l "$d"
  changed "backup in $d"
}

# ====================================================================== deps
step_deps() {
  if [ "$MODE" = docker ]; then
    have curl || { case "$PKG" in apt) apt-get update -qq && apt-get install -y curl ca-certificates ;; apk) apk add --no-cache curl ;; dnf) dnf install -y curl ;; esac; }
    have curl || die "curl is missing and could not be installed"
    say "Docker mode: no build tools needed on the container itself."; return 0
  fi
  case "$PKG" in
    apt) apt-get update -qq || die "apt-get update failed (no network or DNS in the container?)"
         apt-get install -y --no-install-recommends build-essential autoconf automake libssl-dev openssl curl ca-certificates iproute2 procps \
           || die "installing the build tools failed" ;;
    dnf) dnf install -y gcc make autoconf automake openssl-devel openssl curl ca-certificates iproute procps-ng \
           || die "installing the build tools failed" ;;
    *) die "unsupported package manager (needs apt or dnf)" ;;
  esac
  changed "installed the build tools (compiler, autotools, OpenSSL headers, curl)"
  say "Build tools ready."
}

# ====================================================================== build
step_build() {
  local src=/opt/pixelserv-tls/src-$TS blog=/root/pixelserv-build-$TS.log
  mkdir -p "$src" && tar -xzf /root/pixelserv-src.tar.gz -C "$src" || die "cannot unpack the source code"
  cd "$src" || die "cannot enter $src"
  if [ "$MODE" = docker ]; then
    say "Building the container image pixelserv-tls:${NEW_VERSION} (this takes a few minutes) ..."
    docker build -f deploy/Dockerfile -t "pixelserv-tls:${NEW_VERSION}" . > "$blog" 2>&1; local rc=$?
    cat "$blog"; [ $rc = 0 ] || die "docker build failed (see above)"
    setv SRC_DIR "$src"; changed "built the image pixelserv-tls:${NEW_VERSION}"; return 0
  fi
  say "Building ${NEW_VERSION} from source (about a minute; the old version keeps running) ..."
  ( autoreconf -i && ./configure && make -j"$(nproc)" ) > "$blog" 2>&1; local rc=$?
  cat "$blog"
  [ $rc = 0 ] || die "the build failed (see above; log $blog)"
  [ -x ./pixelserv-tls ] || die "the build produced no program"
  local v; v=$(version_of ./pixelserv-tls)
  [ "$v" = "$NEW_VERSION" ] || die "the built program says version '${v}', expected '${NEW_VERSION}'"
  say "Built: $(ls -l pixelserv-tls | awk '{print $5}') bytes, version ${v}"
  bash tests/unit.sh > "/root/pixelserv-unit-$TS.log" 2>&1; rc=$?; cat "/root/pixelserv-unit-$TS.log"
  [ $rc = 0 ] || die "the built-in unit checks failed (see above)"
  setv SRC_DIR "$src"
  changed "built pixelserv-tls ${NEW_VERSION} in $src"
}

# ====================================================================== switch (stop old, install new, start)
unit_text() {  # unit_text full|lite
  local mode=$1
  cat <<UNIT_EOF
# Written by proxmox-deploy.sh (${TS}). The options are on the ExecStart line.
[Unit]
Description=pixelserv-tls, empty responses for blocked ad and tracker hosts
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=/usr/local/bin/pixelserv-tls ${FINAL_ARGS}
Restart=on-failure
RestartSec=3
UMask=0027
UNIT_EOF
  if [ "$mode" = full ]; then
    cat <<UNIT_EOF
User=${RUN_USER}
Group=${RUN_GROUP}
AmbientCapabilities=CAP_NET_BIND_SERVICE
CapabilityBoundingSet=CAP_NET_BIND_SERVICE
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
ReadWritePaths=${CERT_DIR}
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
# AF_NETLINK lets it read the neighbour table (MAC addresses of devices) for the statistics page
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX AF_NETLINK
RestrictNamespaces=yes
LockPersonality=yes
ProtectClock=yes
ProtectHostname=yes
RestrictSUIDSGID=yes
UNIT_EOF
  else
    say "# lite: no sandbox settings (some containers cannot set them up). Starts as root, drops to ${RUN_USER}."
  fi
  cat <<UNIT_EOF

[Install]
WantedBy=multi-user.target
UNIT_EOF
}

start_new_service() {  # start_new_service full|lite -> 0 when it is up
  unit_text "$1" > /etc/systemd/system/pixelserv-tls.service
  systemctl daemon-reload
  systemctl enable pixelserv-tls.service >/dev/null 2>&1
  systemctl restart pixelserv-tls.service
  if wait_listening "$HTTP_PORT" 15 && systemctl is-active --quiet pixelserv-tls.service; then
    setv SERVICE_STARTED_AT "$(date +%s)"
    return 0
  fi
  return 1
}

step_switch() {
  [ -x "${SRC_DIR:-/nonexistent}/pixelserv-tls" ] || [ "$MODE" = docker ] || die "the new program is missing: run the build step first"
  if [ "$MODE" = docker ]; then switch_docker; return $?; fi

  local user group dir args new_ca=0
  dir=${CERT_DIR:-/var/lib/pixelserv}
  user=${OLD_USER:-}
  if [ "$MODE" = none ]; then user=pixelserv; elif [ -z "$user" ]; then user=nobody; fi   # nobody: the program's own default
  if ! id "$user" >/dev/null 2>&1; then
    useradd --system --no-create-home --shell /usr/sbin/nologin "$user" || die "cannot create the user $user"
    changed "created the system user '$user' (no login, no home)"
  fi
  group=$(id -gn "$user")
  setv RUN_USER "$user"; setv RUN_GROUP "$group"

  # options: keep the old ones, make sure the service runs in the foreground
  if [ "$MODE" = none ]; then args="-f -u $user -z $dir -l 2"; else args=${ARGS:-}; fi
  has_opt "$args" -f || args="-f $args"
  [ -n "$(opt_of "$args" -z)" ] || args="$args -z $dir"
  [ -n "$(opt_of "$args" -u)" ] || args="$args -u $user"
  if [ "${ADMIN:-no}" = yes ] && [ -z "$(opt_of "$args" -A)" ]; then args="$args -A ${ADMIN_PORT:-4443}"; fi
  args=$(printf '%s' "$args" | tr -s ' ' | sed 's/^ //; s/ $//')
  setv FINAL_ARGS "$args"
  setv HTTP_PORT "$(opt_of "$args" -p)"; [ -n "$HTTP_PORT" ] || setv HTTP_PORT 80
  setv TLS_PORT "$(opt_of "$args" -k)";  [ -n "$TLS_PORT" ]  || setv TLS_PORT 443
  setv ADMIN_NOW_PORT "$(opt_of "$args" -A)"
  [ -n "$ADMIN_NOW_PORT" ] && setv ADMIN_NOW 1 || setv ADMIN_NOW 0

  # folder, CA, ownership
  mkdir -p "$dir" || die "cannot create $dir"
  if [ ! -f "$dir/ca.crt" ] || [ ! -f "$dir/ca.key" ]; then
    if [ "$MODE" = none ]; then
      openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -keyout "$dir/ca.key" -out "$dir/ca.crt" -subj "/CN=pixelserv-tls CA" 2>/dev/null \
        || die "cannot create the CA"
      new_ca=1; changed "created a new CA (valid 10 years) in $dir"
    else
      note "There is no complete CA (ca.crt + ca.key) in $dir. It is NOT created on an upgrade: HTTPS stays off until you put your CA files there."
    fi
  fi
  setv NEW_CA "$new_ca"
  if [ -f "$dir/ca.key" ] && grep -q ENCRYPTED "$dir/ca.key" && [ ! -f "$dir/ca.key.passphrase" ]; then
    die "ca.key is encrypted. Its passphrase is read from $dir/ca.key.passphrase: put it there yourself (this script never asks for it), then run the script again."
  fi
  chown -R "$user:$group" "$dir" && chmod 750 "$dir" || die "cannot set the owner of $dir"
  [ -f "$dir/ca.key" ] && chmod 600 "$dir/ca.key"
  [ -f "$dir/ca.crt" ] && chmod 644 "$dir/ca.crt"
  [ -f "$dir/ca.key.passphrase" ] && chmod 600 "$dir/ca.key.passphrase"
  changed "owner of $dir set to $user:$group (mode 750, ca.key 600)"

  # stop the old program: SIGTERM, so it saves its statistics first
  case "$MODE" in
    native)
      systemctl stop "$UNIT.service"
      [ "$UNIT" != pixelserv-tls ] && { systemctl disable "$UNIT.service" >/dev/null 2>&1; changed "disabled the old service $UNIT.service"; } ;;
    process)
      kill -TERM "$OLD_PID" 2>/dev/null
      for _ in $(seq 1 15); do kill -0 "$OLD_PID" 2>/dev/null || break; sleep 1; done
      kill -0 "$OLD_PID" 2>/dev/null && { kill -KILL "$OLD_PID"; note "the old process had to be killed"; } ;;
  esac
  [ "$MODE" != none ] && [ -f "$dir/stats.dat" ] && say "stats.dat is in place: $(stat -c '%s bytes, changed %y' "$dir/stats.dat")"
  [ "$MODE" != none ] && [ ! -f "$dir/stats.dat" ] && note "There is no stats.dat: the old version did not save statistics, so the counters start from zero."

  # install and start
  [ -f /usr/local/bin/pixelserv-tls ] && cp -p /usr/local/bin/pixelserv-tls "/usr/local/bin/pixelserv-tls.pre-$TS"
  install -m 0755 "$SRC_DIR/pixelserv-tls" /usr/local/bin/pixelserv-tls || die "cannot install the program"
  changed "installed /usr/local/bin/pixelserv-tls (${NEW_VERSION})"
  mkdir -p /etc/systemd/system
  FINAL_ARGS=$args RUN_USER=$user RUN_GROUP=$group CERT_DIR=$dir
  if start_new_service full; then
    changed "systemd service pixelserv-tls.service written (sandboxed) and started: $args"
  else
    local why; why=$(journalctl -u pixelserv-tls.service -n 15 --no-pager 2>/dev/null; systemctl status pixelserv-tls.service --no-pager 2>/dev/null | tail -8)
    printf '%s\n' "$why"
    if printf '%s' "$why" | grep -Eq '226|NAMESPACE|218|CAPABILITIES|Failed to set up'; then
      note "This container cannot apply the systemd sandbox settings. Falling back to a plain unit (the program still drops to ${user} by itself)."
      systemctl stop pixelserv-tls.service 2>/dev/null
      start_new_service lite || die "the service does not start (see the log lines above)"
      changed "systemd service pixelserv-tls.service written (plain, no sandbox) and started: $args"
    else
      die "the service does not start (see the log lines above)"
    fi
  fi
  setv SERVICE_NAME pixelserv-tls
  say "Service is up."
}

switch_docker() {
  local old=$DOCKER_NAME img="pixelserv-tls:${NEW_VERSION}" args=${ARGS:-} dir=${CERT_DIR:-} indir=${CERT_DIR_IN:-/var/cache/pixelserv}
  [ -n "$dir" ] && [ -d "$dir" ] || die "cannot find the data folder of the container on this system ('${dir}')"
  fmt() { docker inspect -f "$1" "$old"; }
  local restart netmode ports binds capadd capdrop ro tmpfs secopt user
  restart=$(fmt '{{.HostConfig.RestartPolicy.Name}}'); [ -n "$restart" ] && [ "$restart" != no ] || restart=unless-stopped
  netmode=$(fmt '{{.HostConfig.NetworkMode}}')
  ports=$(fmt '{{range $p,$c := .HostConfig.PortBindings}}{{range $c}}-p {{if .HostIp}}{{.HostIp}}:{{end}}{{.HostPort}}:{{$p}} {{end}}{{end}}')
  binds=$(fmt '{{range .HostConfig.Binds}}-v {{.}} {{end}}')
  capadd=$(fmt '{{range .HostConfig.CapAdd}}--cap-add {{.}} {{end}}')
  capdrop=$(fmt '{{range .HostConfig.CapDrop}}--cap-drop {{.}} {{end}}')
  ro=$(fmt '{{.HostConfig.ReadonlyRootfs}}')
  tmpfs=$(fmt '{{range $k,$v := .HostConfig.Tmpfs}}--tmpfs {{$k}}{{if $v}}:{{$v}}{{end}} {{end}}')
  secopt=$(fmt '{{range .HostConfig.SecurityOpt}}--security-opt {{.}} {{end}}')
  user=$(fmt '{{.Config.User}}')
  case "${args%% *}" in pixelserv-tls|*/pixelserv-tls) args=${args#* } ;; esac   # the new image has the program as its entrypoint
  [ -n "$(opt_of "$args" -z)" ] || args="$args -z $indir"
  has_opt "$args" -f || args="-f $args"
  if [ "${ADMIN:-no}" = yes ] && [ -z "$(opt_of "$args" -A)" ]; then
    args="$args -A ${ADMIN_PORT:-4443}"
    [ "$netmode" = host ] || ports="$ports -p ${ADMIN_PORT:-4443}:${ADMIN_PORT:-4443}"
  fi
  args=$(printf '%s' "$args" | tr -s ' ' | sed 's/^ //; s/ $//')
  setv FINAL_ARGS "$args"
  setv HTTP_PORT "$(opt_of "$args" -p)"; [ -n "$HTTP_PORT" ] || setv HTTP_PORT 80
  setv TLS_PORT "$(opt_of "$args" -k)";  [ -n "$TLS_PORT" ]  || setv TLS_PORT 443
  [ -n "$(opt_of "$args" -A)" ] && setv ADMIN_NOW 1 || setv ADMIN_NOW 0
  setv NEW_CA 0; setv RUN_USER nobody
  [ -z "$user" ] && chown -R 65534:65534 "$dir" && changed "owner of $dir set to 65534 (nobody), the user the container drops to"
  [ -f "$dir/ca.key" ] && chmod 600 "$dir/ca.key"

  local run=(docker run -d --name "$old" --restart "$restart")
  [ "$netmode" = host ] && run+=(--network host)
  [ "$ro" = true ] && run+=(--read-only)
  # shellcheck disable=SC2206
  run+=($ports $binds $capadd $capdrop $tmpfs $secopt)
  [ -n "$user" ] && run+=(--user "$user")
  # shellcheck disable=SC2206
  run+=("$img" $args)
  say "Old container: $old (kept as ${old}-old-${TS} until you delete it)"
  say "New container command: ${run[*]}"
  docker stop -t 30 "$old" >/dev/null || die "cannot stop the old container"
  docker rename "$old" "${old}-old-${TS}" || die "cannot rename the old container"
  if ! "${run[@]}"; then
    docker rename "${old}-old-${TS}" "$old"; docker start "$old" >/dev/null
    die "the new container did not start; the old one was started again"
  fi
  # the ports as published on this machine (docker may map 8080:80)
  hostport() { docker inspect -f "{{with (index .NetworkSettings.Ports \"$1/tcp\")}}{{(index . 0).HostPort}}{{end}}" "$old" 2>/dev/null; }
  if [ "$netmode" != host ]; then
    local hp tp ap
    hp=$(hostport "$(opt_of "$args" -p || true)"); [ -n "$(opt_of "$args" -p)" ] || hp=$(hostport 80); [ -n "$hp" ] && setv HTTP_PORT "$hp"
    tp=$(hostport "$(opt_of "$args" -k)");         [ -n "$(opt_of "$args" -k)" ] || tp=$(hostport 443); [ -n "$tp" ] && setv TLS_PORT "$tp"
    ap=$(hostport "$(opt_of "$args" -A)");         [ -n "$(opt_of "$args" -A)" ] && [ -n "$ap" ] && setv ADMIN_HOST "$ap"
  fi
  wait_listening "${HTTP_PORT:-80}" 20 || { docker logs --tail 20 "$old"; die "the new container does not listen on port ${HTTP_PORT:-80}"; }
  setv SERVICE_NAME "$old"
  setv SERVICE_STARTED_AT "$(date +%s)"
  changed "container $old now runs image $img with: $args"
  changed "old container kept as ${old}-old-${TS} (remove it later with: docker rm ${old}-old-${TS})"
}

# ====================================================================== diagnose
step_diagnose() {
  local mode=$MODE svc=pixelserv-tls dir=${CERT_DIR:-/var/lib/pixelserv} args=${FINAL_ARGS:-} up=0 pid= user= d
  [ "$mode" = docker ] && svc=$SERVICE_NAME
  local hp=${HTTP_PORT:-80} tp=${TLS_PORT:-443} ap; ap=${ADMIN_HOST:-$(opt_of "$args" -A)}
  have curl || { have apt-get && apt-get install -y curl >/dev/null 2>&1; }

  # 1. service
  if [ "$mode" = docker ]; then
    [ "$(docker inspect -f '{{.State.Running}}' "$svc" 2>/dev/null)" = true ] && up=1
    pid=$(docker inspect -f '{{.State.Pid}}' "$svc" 2>/dev/null)
  else
    systemctl is-active --quiet pixelserv-tls.service 2>/dev/null && up=1
    pid=$(systemctl show -p MainPID --value pixelserv-tls.service 2>/dev/null)
    echo "--- systemctl status"; systemctl status pixelserv-tls.service --no-pager 2>&1 | head -14; echo "---"
  fi
  [ $up = 1 ] && result PASS service-running "$svc is running" || result FAIL service-running "$svc is not running"
  [ "${pid:-0}" -gt 0 ] 2>/dev/null && { have ps && user=$(ps -o user= -p "$pid" 2>/dev/null | tr -d ' '); }
  if [ -n "$user" ] && [ "$user" != root ]; then result PASS runs-unprivileged "runs as user $user (not root)"
  elif [ -n "$user" ]; then result FAIL runs-unprivileged "runs as root"
  else result PASS runs-unprivileged "could not read the user (container)"; fi

  # 2. listening ports
  local missing= p
  for p in $hp $tp $ap; do listening "$p" || missing="$missing $p"; done
  echo "--- listening TCP ports"; { ss -ltnp 2>/dev/null || ss -ltn 2>/dev/null; } | grep -E ":($hp|$tp${ap:+|$ap})\b"; echo "---"
  [ -z "$missing" ] && result PASS listening-ports "listening on $hp $tp $ap" || result FAIL listening-ports "not listening on:$missing"
  if ss -ltn 2>/dev/null | awk '{print $4}' | grep -q '^\[::\]:'"$hp"'$\|^:::'"$hp"'$'; then note "IPv6: listening on [::]:$hp"; else note "IPv6: not listening (the container may have no IPv6)"; fi

  # 3. logs
  local logs= since=$(( ${SERVICE_STARTED_AT:-$(date +%s)} - 3 ))
  # only what was logged since the service came up for good: lines of an earlier failed try do not count
  if [ "$mode" = docker ]; then logs=$(docker logs --since "$(date -u -d "@$since" +%Y-%m-%dT%H:%M:%S)" "$svc" 2>&1)
  else logs=$(journalctl -u pixelserv-tls.service --since "$(date -d "@$since" '+%Y-%m-%d %H:%M:%S')" --no-pager 2>/dev/null)
       [ -n "$logs" ] || logs=$(systemctl status pixelserv-tls.service --no-pager 2>&1 | tail -15); fi
  echo "--- log lines since the service came up"; printf '%s\n' "$logs" | tail -30; echo "---"
  if printf '%s' "$logs" | grep -Eqi 'Abort:|failed to drop|Unknown user|does not belong to ca|cannot save the statistics|no CA certificate|has EXPIRED|cannot read .*ca.key|status=(1|2[0-9][0-9])/'; then
    result FAIL recent-logs "error lines found: $(printf '%s' "$logs" | grep -Ei 'Abort:|failed to drop|Unknown user|does not belong|cannot save|no CA certificate|EXPIRED|cannot read|status=' | head -2 | tr '\n' ' ')"
  else result PASS recent-logs "no error lines"; fi
  printf '%s' "$logs" | grep -qi 'expires in' && note "CA warning in the log: $(printf '%s' "$logs" | grep -i 'expires in' | tail -1)"

  # 4. version
  local base
  if [ -n "$ap" ]; then base="https://127.0.0.1:$ap"; else base="http://127.0.0.1:$hp"; fi
  local runv; runv=$(curl -sk -m 8 "$base/servstats.txt" 2>/dev/null | sed -n '1p' | grep -o 'pixelserv-tls [0-9][0-9A-Za-z._-]*' | head -1 | cut -d' ' -f2)
  [ -n "$runv" ] && setv RUNNING_VERSION "$runv"
  [ "$runv" = "$NEW_VERSION" ] && result PASS version "running version $runv (expected $NEW_VERSION)" || result FAIL version "running version '${runv}' (expected $NEW_VERSION)"

  # 5. functional tests (real requests)
  local code
  code=$(curl -s -m 8 -o /dev/null -w '%{http_code}' "http://127.0.0.1:$hp/generate_204")
  [ "$code" = 204 ] && result PASS http-generate_204 "HTTP request answered 204" || result FAIL http-generate_204 "answered '$code', expected 204"
  code=$(curl -s -m 8 -o /dev/null -w '%{http_code} %{content_type}' "http://127.0.0.1:$hp/ad.gif")
  [ "$code" = "200 image/gif" ] && result PASS http-gif "empty GIF served" || result FAIL http-gif "got '$code'"
  if [ -f "$dir/ca.crt" ]; then
    code=$(curl -s -m 10 --cacert "$dir/ca.crt" --resolve "px-deploy-check.invalid:$tp:127.0.0.1" -o /dev/null -w '%{http_code} verify=%{ssl_verify_result}' "https://px-deploy-check.invalid:$tp/x.js")
    [ "$code" = "200 verify=0" ] && result PASS https-first-request "new host answered on the first try, certificate verifies against your CA" \
      || result FAIL https-first-request "got '$code' (HTTPS with a certificate made on the spot)"
    rm -f "$dir/px-deploy-check.invalid"
  else result FAIL https-first-request "no ca.crt in $dir: HTTPS cannot work"; fi
  local page; page=$(curl -sk -m 8 "$base/servstats" 2>/dev/null)
  if printf '%s' "$page" | grep -q 'pixelserv-tls statistics'; then
    printf '%s' "$page" | grep -q 'id=devices' && result PASS stats-page "statistics page with the Devices section at $base/servstats" \
      || result FAIL stats-page "the page answers but has no Devices section"
  else result FAIL stats-page "no statistics page at $base/servstats"; fi

  # 6. statistics are saved and carried over
  if [ "$mode" = docker ]; then docker kill -s USR1 "$svc" >/dev/null 2>&1; elif [ "${pid:-0}" -gt 0 ] 2>/dev/null; then kill -USR1 "$pid" 2>/dev/null; fi
  sleep 2
  local age=999
  [ -f "$dir/stats.dat" ] && age=$(( $(date +%s) - $(stat -c %Y "$dir/stats.dat") ))
  [ "$age" -lt 30 ] && result PASS stats-saved "stats.dat written just now ($dir)" || result FAIL stats-saved "stats.dat missing or not updated (age ${age}s): is $dir writable by the service user?"
  local after; after=$(stats_req "$args")
  if [ -n "${BEFORE_REQ:-}" ] && [ -n "$after" ]; then
    [ "$after" -ge "$BEFORE_REQ" ] && result PASS stats-kept "request counter before $BEFORE_REQ, now $after: not reset" || result FAIL stats-kept "request counter fell from $BEFORE_REQ to $after: the statistics were reset"
  else note "stats-kept: no counter before the upgrade to compare with (fresh install, or the old statistics page was off)"; fi

  # 7. permissions
  local bad=
  [ -d "$dir" ] || bad="$bad no-folder"
  if [ "$mode" != docker ] && [ -n "${RUN_USER:-}" ]; then
    have runuser && ! runuser -u "$RUN_USER" -- test -w "$dir" 2>/dev/null && bad="$bad folder-not-writable-by-$RUN_USER"
  fi
  [ -f "$dir/ca.key" ] && [ "$(stat -c %a "$dir/ca.key")" != 600 ] && bad="$bad ca.key-mode-$(stat -c %a "$dir/ca.key")"
  if [ -f "$dir/ca.key" ] && [ -n "${RUN_USER:-}" ] && [ "$mode" != docker ] && [ "$(stat -c %U "$dir/ca.key")" != "$RUN_USER" ]; then bad="$bad ca.key-owner-$(stat -c %U "$dir/ca.key")"; fi
  for d in "$dir"/*; do [ -f "$d" ] && case "$(basename "$d")" in ca.crt|stats.dat|prefetch|clients.*|oui.txt|ca.key*) ;; *) [ "$(stat -c %a "$d")" = 600 ] || bad="$bad ${d##*/}-not-600" ;; esac; done 2>/dev/null
  [ -z "$bad" ] && result PASS permissions "folder, CA key and certificate files have the right owner and mode" || result FAIL permissions "problems:$bad"

  # 8. DNS and network
  local ns gw
  ns=$(awk '/^nameserver/{print $2; exit}' /etc/resolv.conf 2>/dev/null)
  if getent hosts example.com >/dev/null 2>&1; then result PASS dns-resolution "the container resolves names (resolver ${ns:-unknown})"
  else result FAIL dns-resolution "cannot resolve example.com (resolver ${ns:-none in /etc/resolv.conf})"; fi
  gw=$(ip route 2>/dev/null | awk '/^default/{print $3; exit}')
  if [ -n "$gw" ] && { ping -c1 -W2 "$gw" >/dev/null 2>&1 || ! have ping; }; then result PASS network-gateway "default gateway $gw answers"
  else result FAIL network-gateway "default gateway '${gw:-none}' does not answer"; fi
  [ -n "$ns" ] && note "DNS server of this container: $ns. Make sure your blocker (Pi-hole) answers blocked names with ${CT_IP:-the container IP}."
  return 0
}

case "$STEP" in
  detect)   step_detect ;;
  backup)   step_backup ;;
  deps)     step_deps ;;
  build)    step_build ;;
  switch)   step_switch ;;
  diagnose) step_diagnose ;;
  *) echo "usage: $0 detect|backup|deps|build|switch|diagnose"; exit 2 ;;
esac
