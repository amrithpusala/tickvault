variable "subscription_id" {
  description = "The Azure for Students subscription ID (az account show --query id -o tsv)."
  type        = string
}

variable "location" {
  description = "Azure region. Azure for Students restricts some regions; eastus is usually allowed."
  type        = string
  default     = "eastus"
}

variable "vm_size" {
  description = "Cheapest size with 2+ GB RAM (see docs/deploy-azure.md for the cost estimate)."
  type        = string
  default     = "Standard_B1ms"
  validation {
    # Budget rule: the $100 credit is a bridge. Anything larger burns it in weeks.
    condition     = contains(["Standard_B1ms"], var.vm_size)
    error_message = "Budget rule: only Standard_B1ms (x86, 2 GiB). Change docs/deploy-azure.md's estimate before widening this."
  }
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

variable "os_disk_gb" {
  description = "Boot disk. 32 GB is the S4 billing tier; anything up to 32 costs the same."
  type        = number
  default     = 32
  validation {
    condition     = var.os_disk_gb >= 30 && var.os_disk_gb <= 32
    error_message = "Budget rule: 30-32 GB (the S4 tier). The Ubuntu image needs at least 30."
  }
}

variable "data_disk_gb" {
  description = "Standard HDD data disk. 128 GB is the S10 tier; retention peaks around 81 GB."
  type        = number
  default     = 128
  validation {
    condition     = var.data_disk_gb >= 100 && var.data_disk_gb <= 128
    error_message = "Budget rule: 100-128 GB (the S10 tier). 129+ bills as S15 (256 GB), about double."
  }
}

variable "image" {
  description = "Ubuntu 24.04 LTS x64 Gen2 marketplace image. Check with the az command in docs/deploy-azure.md."
  type = object({
    publisher = string
    offer     = string
    sku       = string
  })
  default = {
    publisher = "Canonical"
    offer     = "ubuntu-24_04-lts"
    sku       = "server"
  }
}

variable "create_budget" {
  description = "Create the subscription budget. Set false only if the Students offer rejects it (see docs)."
  type        = bool
  default     = true
}

variable "budget_monthly_usd" {
  description = "Monthly budget. The estimate is about $28/month (docs/deploy-azure.md)."
  type        = number
  default     = 28
}

variable "budget_emails" {
  description = "Addresses that get the budget alerts."
  type        = list(string)
  validation {
    condition     = length(var.budget_emails) > 0
    error_message = "Give at least one address for the budget alerts."
  }
}
