# Same output names as infra/terraform, so the deploy steps read the same.
output "public_ip" {
  value = azurerm_public_ip.tv.ip_address
}

output "ssh" {
  value = "ssh ubuntu@${azurerm_public_ip.tv.ip_address}"
}

output "grafana_tunnel" {
  description = "Then open http://localhost:3000"
  value       = "ssh -N -L 3000:127.0.0.1:3000 ubuntu@${azurerm_public_ip.tv.ip_address}"
}

output "image" {
  value = "${var.image.publisher}:${var.image.offer}:${var.image.sku}:latest"
}
