# Deploying TickVault on Azure for Students (fallback)

This is a fallback for when OCI has no A1 capacity. It's a bridge of about 3.5 months: one B1ms VM
runs the same recorder, retention job and monitoring as the OCI deploy (`infra/README.md`) until
the $100 Students credit runs out. Only `infra/azure/` and one disk-path line in the cloud-init are
specific to Azure. `infra/terraform/` (OCI) is unchanged and still works.

## Cost estimate

Azure Retail Prices API, East US, Linux pay-as-you-go, checked 2026-12-23, 730 h/month. The
Students policy forced `denmarkeast`, which has no published B1ms price, so treat this as
about $3 low (nearby regions are $0.024/h for the VM):

- VM `Standard_B1ms` (x86_64, 1 vCPU, 2 GiB): $0.0207/h = **$15.11**
- Data disk, Standard HDD 128 GB (S10 tier): **$5.89**
- OS disk, Standard HDD 32 GB (S4 tier): **$1.54**
- Public IPv4, Standard static: $0.005/h = **$3.65**
- Standard HDD transactions at $0.0005 per 10,000: **~$2**. This is an estimate. The recorder
  writes about 10.5 GB/day, which is about 0.7M transactions/day at the 16 KiB IO unit. The
  retention job reads and rewrites about as much again. Check the real figure in Cost analysis
  after the first week.
- Boot diagnostics (managed storage) and outbound traffic (websocket subscriptions only):
  cents.

**Total about $28/month, so $100 lasts about 3.5 months** (deploy on 2026-12-24 and it runs
out around early April 2027). It doesn't fit $100/year. That was accepted for a bridge. Other
options considered:

- `Standard_B2pls_v2` (ARM, 4 GiB) is $24.53/month for the VM alone. ARM isn't cheaper on
  Azure.
- The 12-month free VMs (B1s, B2pts v2, B2ats v2) all have 1 GiB. The recorder alone is capped
  at 1 GB, so they're too small.
- A 150 GB disk bills at the S15 tier (256 GB, $11.33). `variables.tf` caps the data disk at
  128 GB for that reason.

Azure for Students needs no credit card. When the credit is used up (or the 12 months end),
Microsoft emails you and the subscription is disabled unless you move it to pay-as-you-go. You
can't get a surprise bill. `variables.tf` allows only these sizes and tiers, so `terraform plan`
fails before you can pick something more expensive.

**Budget alert.** `azurerm_consumption_budget_subscription` sets a $28/month budget. It emails
at 50%, 80% and 100% of actual spend and when the forecast reaches 100%. A budget only sends
alerts and never stops anything. Microsoft's docs disagree on whether this offer supports budgets:
Cost Management's offer table lists Azure for Students as unsupported, but the Education Hub page
"Track usage and create budgets in Azure for Students" says you can create one. If `apply` fails
on the budget, set `create_budget = false` and watch the Education Hub credit page instead (step 6).

## Disk, memory and CPU on this VM

- **Disk.** Retention peaks at about 81 GB (`docs/decisions.md`, "Retention"). A 128 GB disk
  gives about 124 GB after ext4's 1% reserve, so about 43 GB stays free. That's just above
  Grafana's orange threshold (40 GB). If retention stops running, the disk fills in about 4 days.
- **Memory.** 2 GiB total. The recorder is capped at 1 GB (`--memory 1g`), which leaves about
  1 GB for Ubuntu, Docker, Prometheus, Grafana and node_exporter. The dashboard has no
  host-memory panel, so on the first day check `free -m` and `dmesg | grep -i oom` on the VM,
  as well as Grafana's "Recorder memory".
- **CPU.** B1ms is burstable: it runs at full speed while it has CPU credits and falls back to
  its baseline when they run out. The daily retention job (zstd -9 on about 8.7 GB) is the
  biggest burst. Check the VM's "CPU Credits Remaining" metric in the portal after the first
  00:30 UTC run.

## 1. Azure for Students signup (you do this)

1. Go to https://azure.microsoft.com/free/students and choose **Start free**.
2. Sign in with your school email (or a Microsoft account linked to it) and verify you're a
   student. There's no credit card step.
3. When it finishes, the portal shows an **Azure for Students** subscription. **Education** (the
   Education Hub) shows the remaining credit.

## 2. Local tools

```sh
brew install azure-cli terraform
az login                                   # opens a browser
az account list -o table                   # find the "Azure for Students" row
az account set --subscription "Azure for Students"
az account show --query id -o tsv          # this is subscription_id
```

The provider is set to `resource_provider_registrations = "none"`, so register only the providers
this uses (one time, a few minutes each):

```sh
for ns in Microsoft.Compute Microsoft.Network Microsoft.Storage Microsoft.Consumption; do
  az provider register --namespace $ns
done
az provider list --query "[?registrationState=='Registered'].namespace" -o tsv | sort
```

Check that the image still exists and the size is offered in your region. Students subscriptions
carry an "Allowed resource deployment regions" policy (see it with `az policy assignment list`),
so `eastus` can be refused. On the account used for the first deploy it allowed only
germanywestcentral, austriaeast, chilecentral, denmarkeast and westus3, and only denmarkeast
offered B1ms, so `terraform.tfvars` sets `location = "denmarkeast"`. Check yours:

```sh
az vm image list --publisher Canonical --offer ubuntu-24_04-lts --sku server --all -o table | tail -3
az vm list-skus -l <region> --resource-type virtualMachines --query "[?name=='Standard_B1ms'].restrictions" -o json   # [] is not enough: the size must be listed at all
```

## 3. Apply

```sh
cd infra/azure
cp terraform.tfvars.example terraform.tfvars   # subscription_id, your IP/32, alert email
terraform init
terraform plan        # read it: 11 resources plus the budget (12), and nothing else
terraform apply
```

`plan` should list exactly: resource group, VNet, subnet, NSG (one inbound rule: TCP 22 from
`ssh_ingress_cidr`), two NSG associations (subnet and NIC), public IP (Standard, static), NIC,
VM (B1ms, 32 GB Standard HDD OS disk), data disk (128 GB Standard HDD, `prevent_destroy`), data
disk attachment (LUN 0) and the budget. No load balancer, NAT gateway, Bastion, backup vault or
storage account is created. Boot diagnostics use Azure's managed storage account.

On first boot, cloud-init (the shared `infra/terraform/cloud-init.yaml`) installs Docker, creates
the `tickvault` user and formats and mounts the data disk at `/var/lib/tickvault` (`LABEL=tvdata`).
`main.tf` swaps in the one Azure-specific detail: it waits for `/dev/disk/azure/data/by-lun/0` or
`/dev/disk/azure/scsi1/lun0` instead of the OCI device path.

## 4. Deploy

CI publishes a multi-arch image (`linux/arm64` and `linux/amd64`) for every commit on main, so the
same command works on OCI and Azure. Docker pulls the right architecture by itself.

```sh
../scripts/deploy.sh ubuntu@$(terraform output -raw public_ip)
```

The package is public, so the VM pulls without a login. A private fork sets `GHCR_TOKEN` (a
classic PAT with only `read:packages`) and the script runs `docker login` on the VM first.

Then check the disk is mounted:

```sh
ssh ubuntu@$(terraform output -raw public_ip) 'findmnt /var/lib/tickvault; ls -l /dev/disk/azure/'
```

## 5. Soak run on the VM

`infra/scripts/soak.sh` scrapes the running recorder every 10 s into `runs/<UTC>/metrics.csv`,
verifies every segment sealed during the run with tv-inspect, and prints per-feed checksum
checks and failures, gaps, resyncs, reconnects and peak RSS against the 1 GB budget. On the VM
it attaches to the systemd recorder and runs tv-inspect from the image:

```sh
rsync -az infra/scripts/soak.sh infra/scripts/soak-report.py ubuntu@<ip>:tickvault-deploy/
ssh ubuntu@<ip>
image=$(sed -n 's/^TV_IMAGE=//p' /etc/tickvault/image.env)
cd ~/tickvault-deploy && run=$HOME/soak-$(date -u +%Y%m%d); TV_RUN_DIR=$run \
  TV_INSPECT="sudo docker run --rm -v /var/lib/tickvault/data:/var/lib/tickvault/data:ro -v $run:$run --entrypoint tv-inspect $image" \
  nohup ./soak.sh 86400 >soak.out 2>&1 &
```

Locally, `make soak DURATION=1800` starts its own recorder.

## Copying recordings to your Mac

`infra/scripts/sync-from-vm.sh` keeps a rolling 7-day copy of the compressed events segments in
`~/tickvault-data/events/<exchange>/<symbol>/<YYYY-MM-DD>/<HH>.seg.zst` (about 14 GB, then
roughly 2 GB a day). It is read-only on the VM: one `find` and an rsync pull, no `--delete`.

- Only `.seg.zst` events; no raw, and nothing is decompressed. The VM compresses a day after it
  ends (00:30 UTC), so today's open `.seg` files are skipped.
- Local days older than the window are removed, only under `~/tickvault-data/events`.
- It refuses (exit 3) if free space after the transfer would be under 20 GB, and (exit 4) if the
  month's downloads would pass 80 GB (Azure's free egress is 100 GB a month). Bytes per run and
  the month total go to `~/tickvault-data/.sync-state/sync.log`.
- Put the address in `~/.config/tickvault/sync.env` (`TV_SYNC_HOST=ubuntu@<vm-ip>`), so it stays
  out of the repo. Try `infra/scripts/sync-from-vm.sh --dry-run` first.
- `infra/launchd/dev.tickvault.sync.plist` runs it daily at 11:30. Copy it to
  `~/Library/LaunchAgents/` and `launchctl load` it yourself; nothing loads it for you.

`infra/scripts/tv-stats.py` prints totals from the VM's Prometheus over ssh (GET queries only):
book updates, feed uptime %, Kraken checksums checked and failed, gaps and dropped items, over
`--window` (default 30d). It reads Prometheus, so the totals survive recorder restarts.
Example: `TV_SYNC_HOST=ubuntu@<vm-ip> infra/scripts/tv-stats.py --window 7d`.

## 6. Grafana

```sh
$(terraform output -raw grafana_tunnel)   # then open http://localhost:3000
# user admin, password: ssh ubuntu@<ip> sudo cat /opt/tickvault/monitoring/.env
```

## 7. Watching the credit

- Portal > **Education** > Overview: remaining credit and the renewal date.
- Portal > **Cost Management** > Cost analysis, scoped to the subscription (if your offer
  shows it): daily cost by resource. Check the Standard HDD transaction line after a week.
- The budget emails at $14, $22.40 and $28 actual spend, and on the forecast.

## Survives reboots

The same as OCI (`infra/README.md`, "Survives reboots and stops"): fstab mount with `nofail`,
enabled units, `RequiresMountsFor`, and `Persistent=true` on the retention timer. Azure doesn't
stop idle VMs, but a host maintenance event can reboot it.

## Teardown, or moving back to OCI

1. Apply `infra/terraform` (OCI) when A1 capacity is back and deploy there.
2. Copy anything you want to keep from the Azure data disk, e.g.
   `rsync -az ubuntu@<azure-ip>:/var/lib/tickvault/data/raw/ ubuntu@<oci-ip>:...` (run from a
   machine that can reach both, or go through your laptop).
3. Stop the recorder: `ssh ubuntu@<azure-ip> sudo systemctl stop tv-recorder`.
4. `terraform destroy` stops at the data disk on purpose (`prevent_destroy`). Once the data is
   safe, remove that lifecycle block locally and destroy again, or delete the whole resource group
   in the portal (`tickvault-rg`).
