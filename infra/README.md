# Deploying TickVault on OCI Always Free

If OCI has no A1 capacity, see [docs/deploy-azure.md](../docs/deploy-azure.md) for the Azure for
Students fallback (`infra/azure/`).

One Ampere A1 VM records the six default feeds 24/7. Prometheus, Grafana and node_exporter
run in Docker on the same VM. Only SSH is reachable from outside.

## Account rules (Free Tier, not pay-as-you-go)

Everything here must stay Always Free-eligible: one `VM.Standard.A1.Flex` at most 2 OCPU / 12 GB,
boot + block volumes under 200 GB, default VCN networking, no load balancers, no paid shapes, no
Object Storage beyond the free tier. `variables.tf` enforces the OCPU, memory and disk caps, so
`terraform plan` fails before it gets past them.

## What `terraform apply` creates

| Resource | Terraform | Always Free? |
|---|---|---|
| VCN `10.0.0.0/16` | `oci_core_vcn.tv` | Yes. VCNs are free. |
| Internet gateway | `oci_core_internet_gateway.tv` | Yes. Needed for the public IP. |
| Default route table (adopted, not created) | `oci_core_default_route_table.tv` | Yes. The VCN's own table, with a 0.0.0.0/0 route to the IGW. |
| Default security list (adopted, not created) | `oci_core_default_security_list.tv` | Yes. Ingress: TCP 22 from `ssh_ingress_cidr`, plus ICMP 3/4. |
| Public subnet `10.0.0.0/24` | `oci_core_subnet.tv` | Yes. |
| VM `VM.Standard.A1.Flex`, 2 OCPU / 12 GB, Ubuntu 24.04 aarch64, ephemeral public IP | `oci_core_instance.tv` | Yes, within the A1 free allowance. An ephemeral IP is free. |
| Boot volume 50 GB, Balanced (10 VPU/GB) | part of the instance | Yes. Counts toward the 200 GB. |
| Block volume 140 GB, Balanced (10 VPU/GB) | `oci_core_volume.data` | Yes. 50 + 140 = 190 GB, under 200. |
| Paravirtualized volume attachment | `oci_core_volume_attachment.data` | Yes. Attachments aren't billed. |

None of these are created: load balancers, NAT or service gateways, reserved public IPs, Object
Storage buckets, volume backup policies, or higher-performance VPUs.

## First deploy

```sh
# 1. API key: OCI console > Profile > API keys > Add API key, save the shown snippet to ~/.oci/config
cd infra/terraform
cp terraform.tfvars.example terraform.tfvars   # fill in region, tenancy, your IP/32
terraform init
terraform plan                                  # read it: only the 7 resources above (+2 adopted defaults)
terraform apply
# 2. Push to main and wait for CI's "release image (multi-arch manifest)" job (it pushes
#    ghcr.io/amrithpusala/tickvault:sha-<commit>). Then install it; the first time, pass a classic
#    PAT with only read:packages, because the package is private like the repo:
GHCR_TOKEN=ghp_xxx ../scripts/deploy.sh ubuntu@$(terraform output -raw public_ip)
# 3. Grafana: run this, open http://localhost:3000 (user admin, password from `sudo cat /opt/tickvault/monitoring/.env`)
$(terraform output -raw grafana_tunnel)
```

If the apply fails with `Out of host capacity`, A1 is full in that AD. Set
`availability_domain_index` to another AD, or retry later.

## Survives reboots and stops

Oracle may stop idle Always Free VMs. When it starts again, everything comes back without a login:

- `/var/lib/tickvault` is mounted from fstab (`LABEL=tvdata`, `nofail`).
- `tv-recorder.service` (runs the GHCR image with `docker run`) is enabled, `Restart=always`, and has
  `RequiresMountsFor=/var/lib/tickvault`, so it never writes to the boot disk if the volume is missing.
- `docker.service` and `tv-monitoring.service` (runs `docker compose up -d`) are enabled. Containers
  also have `restart: unless-stopped`.
- `tv-freshness.timer` and `tv-retention.timer` are enabled. Retention has `Persistent=true`, so a
  00:30 run missed while the VM was stopped happens right after boot.

Check after a reboot: `sudo reboot`, wait a minute, then
`systemctl is-active tv-recorder tv-monitoring tv-freshness.timer tv-retention.timer`.

## Spotting a stopped VM

The **Last data written** panel (top left of the TickVault dashboard, which is also Grafana's home
page) shows seconds since the newest segment file on the data volume changed: green under 1 min,
orange under 5 min, red after that. `tv-freshness` reads it from disk every 15 s, so it doesn't depend
on the recorder's own counters. Next to it, **VM booted** shows the last boot. In the bytes-written
chart, a stopped VM shows up as a gap.

Grafana runs on the same VM. While the VM is stopped, the tunnel or the whole dashboard won't load,
and that is itself the signal. After the VM restarts, the gap and the recent boot time show how long it was down.

## Retention and disk

`tv-retention` runs daily at 00:30 UTC. It keeps raw for 30 days, zstd-compresses sealed hourly
events files (about 4.2x) and keeps events for 7 days. It deletes nothing that tv-inspect hasn't just
verified. Steady state peaks around 81 GB of the 140 GB volume, about 55 GB free. If the job stops,
the disk fills in about 5 days. Numbers and reasoning are in `docs/decisions.md` under "Retention".

If **Retention: failed files** is above 0, the log names the files:
`journalctl -u tv-retention`. They are usually a torn tail from a hard crash. Look at the file with
`tv-inspect`, then move it out of the data tree, for example to `/var/lib/tickvault/quarantine/`,
or delete it. The next run then succeeds. Run it by hand with
`sudo systemctl start tv-retention`.

## Day 2

- Redeploy after code changes: push to main, wait for the image job, then
  `infra/scripts/deploy.sh ubuntu@<ip>`. It pulls `sha-<HEAD>` and restarts gracefully, keeping data.
  `deploy.sh ubuntu@<ip> main` takes the newest image, and `sha-<older commit>` rolls back.
- Logs: `journalctl -u tv-recorder -f`
- Verify segments: `docker run --rm -v /var/lib/tickvault/data:/d:ro $(. /etc/tickvault/image.env; echo $TV_IMAGE) tv-inspect /d`
- `terraform destroy` stops at the data volume (`prevent_destroy`). That's deliberate.
