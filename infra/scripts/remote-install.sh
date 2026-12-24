#!/bin/bash
# Runs on the VM as the ubuntu user. Called by deploy.sh with the image reference.
set -euo pipefail
image=${1:?image}
vm=$HOME/tickvault-deploy/vm

# cloud-init waits 10 min for the data volume; if it was attached later, set it up now.
mountpoint -q /var/lib/tickvault || sudo /usr/local/sbin/tv-setup-data-volume
mountpoint -q /var/lib/tickvault || { echo "data volume not mounted at /var/lib/tickvault" >&2; exit 1; }

echo "==> pulling $image"
docker pull "$image"

uid=$(id -u tickvault) gid=$(id -g tickvault)
sudo install -d -m 0755 /opt/tickvault/bin /opt/tickvault/monitoring /etc/tickvault
sudo install -d -o tickvault -g tickvault /var/lib/tickvault/data /var/lib/tickvault/tmp \
  /var/lib/node_exporter/textfile
printf 'TV_IMAGE=%s\nTV_UID=%s\nTV_GID=%s\n' "$image" "$uid" "$gid" |
  sudo install -m 0644 /dev/stdin /etc/tickvault/image.env
sudo install -m 0755 "$vm/tv-freshness" /opt/tickvault/bin/
sudo install -m 0644 "$vm/tickvault.toml" /etc/tickvault/tickvault.toml
sudo install -m 0644 "$vm"/systemd/*.service "$vm"/systemd/*.timer /etc/systemd/system/

sudo rsync -a --delete --exclude .env "$vm/monitoring/" /opt/tickvault/monitoring/
if ! sudo test -f /opt/tickvault/monitoring/.env; then
  echo "GF_SECURITY_ADMIN_PASSWORD=$(openssl rand -base64 24 | tr -d '/+=')" |
    sudo install -m 0600 /dev/stdin /opt/tickvault/monitoring/.env
  echo "Grafana admin password generated: sudo cat /opt/tickvault/monitoring/.env"
fi

sudo systemctl daemon-reload
# enable = start on every boot (Oracle may stop idle Always Free VMs).
sudo systemctl enable docker tv-recorder.service tv-monitoring.service \
  tv-freshness.timer tv-retention.timer
sudo systemctl restart tv-recorder.service      # graceful: SIGTERM via docker stop
sudo systemctl restart tv-monitoring.service
sudo systemctl start tv-freshness.timer tv-retention.timer
docker image prune -f --filter "until=168h" >/dev/null

sleep 20
echo "==> status"
systemctl is-active tv-recorder tv-monitoring tv-freshness.timer tv-retention.timer
systemctl list-timers tv-retention.timer --no-pager | head -2
curl -fsS 127.0.0.1:9100/metrics | grep -E '^tv_feed_connected' || true
cat /var/lib/node_exporter/textfile/tickvault.prom 2>/dev/null || true
docker compose -f /opt/tickvault/monitoring/docker-compose.yml ps --format '{{.Service}}: {{.State}}'
