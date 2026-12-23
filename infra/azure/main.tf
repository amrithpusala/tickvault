# Azure for Students fallback while OCI has no A1 capacity. A ~3-month bridge: the $100 credit
# lasts about 3.5 months at the estimate in docs/deploy-azure.md.
# Same VM layout as infra/terraform (OCI): one VM, a separate data disk that survives VM
# replacement, only SSH from one CIDR. The OCI cloud-init is reused, with one Azure line swapped.

locals {
  name = "tickvault"

  # The OCI cloud-init waits for the data volume at its paravirtualized device path. On Azure
  # the disk at LUN 0 has a stable udev symlink instead: /dev/disk/azure/data/by-lun/0 from
  # azure-vm-utils on newer images, /dev/disk/azure/scsi1/lun0 from walinuxagent's rules on
  # older ones. Wait for whichever appears; Terraform attaches the disk after the VM boots.
  oci_cloud_init = file("${path.module}/../terraform/cloud-init.yaml")
  oci_dev_line   = "dev=/dev/oracleoci/oraclevdb"
  oci_wait_line  = "for _ in $(seq 1 120); do [ -e \"$dev\" ] && break; sleep 5; done"
  azure_dev_line = "dev=/dev/disk/azure/scsi1/lun0"
  azure_wait_line = join("; ", [
    "for _ in $(seq 1 120); do for d in /dev/disk/azure/data/by-lun/0 /dev/disk/azure/scsi1/lun0",
    "do [ -e \"$d\" ] && { dev=$(readlink -f \"$d\"); break 2; }; done; sleep 5; done",
  ])
  cloud_init = replace(
    replace(local.oci_cloud_init, local.oci_dev_line, local.azure_dev_line),
    local.oci_wait_line, local.azure_wait_line,
  )

  # Month the budget starts: the current one, fixed at first apply (see the budget's lifecycle).
  budget_start = formatdate("YYYY-MM-01'T'00:00:00Z", timestamp())
}

resource "azurerm_resource_group" "tv" {
  name     = "${local.name}-rg"
  location = var.location
}

# ---------- Network: one VNet and subnet, an NSG with only SSH from one CIDR ----------

resource "azurerm_virtual_network" "tv" {
  name                = "${local.name}-vnet"
  location            = azurerm_resource_group.tv.location
  resource_group_name = azurerm_resource_group.tv.name
  address_space       = ["10.0.0.0/16"]
}

resource "azurerm_subnet" "tv" {
  name                 = "${local.name}-public"
  resource_group_name  = azurerm_resource_group.tv.name
  virtual_network_name = azurerm_virtual_network.tv.name
  address_prefixes     = ["10.0.0.0/24"]
}

# Azure's built-in rules (priority 65000+) allow VNet and load balancer traffic and deny all
# other inbound, so the one rule below is the only way in. Grafana, Prometheus and metrics
# listen on 127.0.0.1 and are reached through an SSH tunnel.
resource "azurerm_network_security_group" "tv" {
  name                = "${local.name}-nsg"
  location            = azurerm_resource_group.tv.location
  resource_group_name = azurerm_resource_group.tv.name

  security_rule {
    name                       = "ssh-from-admin"
    priority                   = 100
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Tcp"
    source_port_range          = "*"
    destination_port_range     = "22"
    source_address_prefix      = var.ssh_ingress_cidr
    destination_address_prefix = "*"
  }
}

resource "azurerm_subnet_network_security_group_association" "tv" {
  subnet_id                 = azurerm_subnet.tv.id
  network_security_group_id = azurerm_network_security_group.tv.id
}

# Standard SKU (Basic public IPs are retired). Standard IPs are closed to inbound traffic
# unless an NSG allows it, and the NSG allows only SSH.
resource "azurerm_public_ip" "tv" {
  name                = "${local.name}-ip"
  location            = azurerm_resource_group.tv.location
  resource_group_name = azurerm_resource_group.tv.name
  allocation_method   = "Static"
  sku                 = "Standard"
}

resource "azurerm_network_interface" "tv" {
  name                = "${local.name}-nic"
  location            = azurerm_resource_group.tv.location
  resource_group_name = azurerm_resource_group.tv.name

  ip_configuration {
    name                          = "primary"
    subnet_id                     = azurerm_subnet.tv.id
    private_ip_address_allocation = "Dynamic"
    public_ip_address_id          = azurerm_public_ip.tv.id
  }
}

# Belt and braces: the same NSG on the NIC, so the rule holds even if the subnet changes.
resource "azurerm_network_interface_security_group_association" "tv" {
  network_interface_id      = azurerm_network_interface.tv.id
  network_security_group_id = azurerm_network_security_group.tv.id
}

# ---------- Compute ----------

resource "azurerm_linux_virtual_machine" "tv" {
  name                  = local.name
  computer_name         = local.name
  location              = azurerm_resource_group.tv.location
  resource_group_name   = azurerm_resource_group.tv.name
  size                  = var.vm_size
  network_interface_ids = [azurerm_network_interface.tv.id]

  # "ubuntu", as on OCI, so deploy.sh and cloud-init's `usermod -aG docker ubuntu` work unchanged.
  admin_username                  = "ubuntu"
  disable_password_authentication = true
  admin_ssh_key {
    username   = "ubuntu"
    public_key = trimspace(file(pathexpand(var.ssh_public_key_path)))
  }

  os_disk {
    name                 = "${local.name}-os"
    caching              = "ReadWrite"
    storage_account_type = "Standard_LRS" # Standard HDD, S4 tier at 32 GB
    disk_size_gb         = var.os_disk_gb
  }

  source_image_reference {
    publisher = var.image.publisher
    offer     = var.image.offer
    sku       = var.image.sku
    version   = "latest"
  }

  custom_data = base64encode(local.cloud_init)

  # Boot diagnostics into a managed storage account, free for the serial console and screenshot.
  boot_diagnostics {}

  # Don't replace the VM (and lose its boot disk) when Canonical publishes a newer image or
  # cloud-init changes; cloud-init only runs on first boot anyway.
  lifecycle {
    ignore_changes = [source_image_reference[0].version, custom_data]

    precondition {
      condition = (
        !strcontains(local.cloud_init, local.oci_dev_line) &&
        !strcontains(local.cloud_init, local.oci_wait_line) &&
        strcontains(local.cloud_init, local.azure_wait_line)
      )
      error_message = "infra/terraform/cloud-init.yaml changed: the Azure data-disk swap in main.tf no longer matches."
    }
  }
}

# ---------- Data disk (survives VM replacement) ----------

resource "azurerm_managed_disk" "data" {
  name                 = "${local.name}-data"
  location             = azurerm_resource_group.tv.location
  resource_group_name  = azurerm_resource_group.tv.name
  storage_account_type = "Standard_LRS" # Standard HDD, S10 tier at 128 GB
  create_option        = "Empty"
  disk_size_gb         = var.data_disk_gb

  # Recorded data lives here. `terraform destroy` stops at this resource on purpose.
  lifecycle {
    prevent_destroy = true
  }
}

resource "azurerm_virtual_machine_data_disk_attachment" "data" {
  managed_disk_id    = azurerm_managed_disk.data.id
  virtual_machine_id = azurerm_linux_virtual_machine.tv.id
  lun                = 0
  caching            = "None" # recorder writes are sequential and fsynced; host cache adds nothing
}

# ---------- Budget alert ----------

data "azurerm_subscription" "current" {}

# Alerts only: a budget never stops spending. On Azure for Students nothing is billed past the
# credit (the subscription is disabled instead), so this warns before the bridge ends early.
resource "azurerm_consumption_budget_subscription" "tv" {
  count           = var.create_budget ? 1 : 0
  name            = "${local.name}-monthly"
  subscription_id = data.azurerm_subscription.current.id
  amount          = var.budget_monthly_usd
  time_grain      = "Monthly"

  time_period {
    start_date = local.budget_start
  }

  dynamic "notification" {
    for_each = [50, 80, 100]
    content {
      enabled        = true
      threshold      = notification.value
      threshold_type = "Actual"
      operator       = "GreaterThanOrEqualTo"
      contact_emails = var.budget_emails
    }
  }

  notification {
    enabled        = true
    threshold      = 100
    threshold_type = "Forecasted"
    operator       = "GreaterThanOrEqualTo"
    contact_emails = var.budget_emails
  }

  # timestamp() changes on every plan; the start month is fixed at the first apply.
  lifecycle {
    ignore_changes = [time_period]
  }
}
