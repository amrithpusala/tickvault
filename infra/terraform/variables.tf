variable "oci_profile" {
  description = "Profile name in ~/.oci/config."
  type        = string
  default     = "DEFAULT"
}

variable "region" {
  description = "Home region of the tenancy (Always Free resources must live in the home region)."
  type        = string
}

variable "tenancy_ocid" {
  description = "Tenancy OCID (used to list availability domains)."
  type        = string
}

variable "compartment_ocid" {
  description = "Compartment for every resource. Defaults to the tenancy root compartment."
  type        = string
  default     = null
}

variable "availability_domain_index" {
  description = "Which AD to use (0-based). Change this if A1 reports 'Out of host capacity'."
  type        = number
  default     = 0
}

variable "ssh_public_key_path" {
  description = "Public key installed for the ubuntu user."
  type        = string
  default     = "~/.ssh/id_ed25519.pub"
}

variable "ssh_ingress_cidr" {
  description = "Only this CIDR may reach port 22, e.g. \"203.0.113.7/32\". No other port is opened."
  type        = string
  validation {
    condition     = can(cidrhost(var.ssh_ingress_cidr, 0))
    error_message = "ssh_ingress_cidr must be a CIDR block."
  }
}

# Hard caps from the account rules: Free Tier, not pay-as-you-go.
variable "ocpus" {
  type    = number
  default = 2
  validation {
    condition     = var.ocpus >= 1 && var.ocpus <= 2
    error_message = "Account rule: at most 2 OCPUs."
  }
}

variable "memory_gb" {
  type    = number
  default = 12
  validation {
    condition     = var.memory_gb >= 1 && var.memory_gb <= 12
    error_message = "Account rule: at most 12 GB memory."
  }
}

variable "boot_volume_gb" {
  type    = number
  default = 50
  validation {
    condition     = var.boot_volume_gb >= 50
    error_message = "OCI's minimum boot volume is 50 GB."
  }
}

variable "data_volume_gb" {
  description = "Block volume for recorded data. boot + data must stay under 200 GB."
  type        = number
  default     = 140
  validation {
    condition     = var.data_volume_gb >= 50
    error_message = "OCI's minimum block volume is 50 GB."
  }
}
