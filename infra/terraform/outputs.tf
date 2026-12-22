output "public_ip" {
  value = oci_core_instance.tv.public_ip
}

output "ssh" {
  value = "ssh ubuntu@${oci_core_instance.tv.public_ip}"
}

output "grafana_tunnel" {
  description = "Then open http://localhost:3000"
  value       = "ssh -N -L 3000:127.0.0.1:3000 ubuntu@${oci_core_instance.tv.public_ip}"
}

output "image" {
  value = data.oci_core_images.ubuntu.images[0].display_name
}
