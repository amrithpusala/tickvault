# Every resource here is Always Free-eligible. See ../README.md for the per-resource list.

locals {
  compartment_id = coalesce(var.compartment_ocid, var.tenancy_ocid)
  ad_name        = data.oci_identity_availability_domains.ads.availability_domains[var.availability_domain_index].name
  vpus_balanced  = 10 # "Balanced" performance, the free default. Higher VPUs are billed.
}

data "oci_identity_availability_domains" "ads" {
  compartment_id = var.tenancy_ocid
}

# Newest full (not Minimal) Ubuntu 24.04 aarch64 platform image for A1.
data "oci_core_images" "ubuntu" {
  compartment_id           = local.compartment_id
  operating_system         = "Canonical Ubuntu"
  operating_system_version = "24.04"
  shape                    = "VM.Standard.A1.Flex"
  sort_by                  = "TIMECREATED"
  sort_order               = "DESC"

  filter {
    name   = "display_name"
    values = ["^Canonical-Ubuntu-24\\.04-aarch64-.*"]
    regex  = true
  }
}

# ---------- Network: one VCN, the VCN's default route table and security list ----------

resource "oci_core_vcn" "tv" {
  compartment_id = local.compartment_id
  cidr_blocks    = ["10.0.0.0/16"]
  display_name   = "tickvault-vcn"
  dns_label      = "tickvault"
}

resource "oci_core_internet_gateway" "tv" {
  compartment_id = local.compartment_id
  vcn_id         = oci_core_vcn.tv.id
  display_name   = "tickvault-igw"
  enabled        = true
}

# Adopts the VCN's built-in route table (no new table is created).
resource "oci_core_default_route_table" "tv" {
  manage_default_resource_id = oci_core_vcn.tv.default_route_table_id
  route_rules {
    destination       = "0.0.0.0/0"
    destination_type  = "CIDR_BLOCK"
    network_entity_id = oci_core_internet_gateway.tv.id
  }
}

# Adopts the VCN's built-in security list. Only SSH from one CIDR comes in.
# Grafana, Prometheus and metrics listen on 127.0.0.1 and are reached through an SSH tunnel.
resource "oci_core_default_security_list" "tv" {
  manage_default_resource_id = oci_core_vcn.tv.default_security_list_id

  egress_security_rules {
    destination = "0.0.0.0/0"
    protocol    = "all"
  }

  ingress_security_rules {
    source   = var.ssh_ingress_cidr
    protocol = "6" # TCP
    tcp_options {
      min = 22
      max = 22
    }
  }

  # Path MTU discovery.
  ingress_security_rules {
    source   = "0.0.0.0/0"
    protocol = "1" # ICMP
    icmp_options {
      type = 3
      code = 4
    }
  }
}

resource "oci_core_subnet" "tv" {
  compartment_id    = local.compartment_id
  vcn_id            = oci_core_vcn.tv.id
  cidr_block        = "10.0.0.0/24"
  display_name      = "tickvault-public"
  dns_label         = "pub"
  route_table_id    = oci_core_vcn.tv.default_route_table_id
  security_list_ids = [oci_core_vcn.tv.default_security_list_id]
}

# ---------- Compute ----------

resource "oci_core_instance" "tv" {
  compartment_id      = local.compartment_id
  availability_domain = local.ad_name
  display_name        = "tickvault"
  shape               = "VM.Standard.A1.Flex"

  shape_config {
    ocpus         = var.ocpus
    memory_in_gbs = var.memory_gb
  }

  source_details {
    source_type             = "image"
    source_id               = data.oci_core_images.ubuntu.images[0].id
    boot_volume_size_in_gbs = var.boot_volume_gb
    boot_volume_vpus_per_gb = local.vpus_balanced
  }

  create_vnic_details {
    subnet_id        = oci_core_subnet.tv.id
    assign_public_ip = true # ephemeral public IP (free), not a reserved one
    hostname_label   = "tickvault"
  }

  metadata = {
    ssh_authorized_keys = trimspace(file(pathexpand(var.ssh_public_key_path)))
    user_data           = base64encode(file("${path.module}/cloud-init.yaml"))
  }

  # Don't replace the VM (and lose its boot disk) when Canonical publishes a newer image
  # or cloud-init changes; cloud-init only runs on first boot anyway.
  lifecycle {
    ignore_changes = [source_details[0].source_id, metadata["user_data"]]

    precondition {
      condition     = var.boot_volume_gb + var.data_volume_gb < 200
      error_message = "Account rule: boot + block volumes must total under 200 GB."
    }
  }
}

# ---------- Data volume (survives VM replacement) ----------

resource "oci_core_volume" "data" {
  compartment_id = local.compartment_id
  # Always the VM's AD: a volume only attaches to an instance in its own AD, and A1 capacity
  # decides where the VM lands.
  availability_domain = oci_core_instance.tv.availability_domain
  display_name        = "tickvault-data"
  size_in_gbs         = var.data_volume_gb
  vpus_per_gb         = local.vpus_balanced

  # Recorded data lives here. `terraform destroy` stops at this resource on purpose.
  lifecycle {
    prevent_destroy = true
  }
}

resource "oci_core_volume_attachment" "data" {
  attachment_type = "paravirtualized"
  instance_id     = oci_core_instance.tv.id
  volume_id       = oci_core_volume.data.id
  device          = "/dev/oracleoci/oraclevdb"
}
