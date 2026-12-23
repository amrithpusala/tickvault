terraform {
  required_version = ">= 1.6"
  required_providers {
    azurerm = {
      source  = "hashicorp/azurerm"
      version = "~> 5.0"
    }
  }
}

# Credentials come from `az login` (Azure CLI). Nothing secret lives in this directory.
provider "azurerm" {
  features {}
  subscription_id = var.subscription_id
  # The Students subscription can't register every resource provider; register only what
  # main.tf uses (docs/deploy-azure.md lists them).
  resource_provider_registrations = "none"
}
