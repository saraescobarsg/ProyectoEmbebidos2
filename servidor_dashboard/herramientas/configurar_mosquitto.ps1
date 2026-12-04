# configurar_mosquitto.ps1
# Permite que el ESP32 (otro equipo de la red) se conecte a Mosquitto.
# DEBE ejecutarse en una PowerShell abierta como ADMINISTRADOR.
#
# Que hace:
#   1. Guarda una copia de seguridad de mosquitto.conf (solo la primera vez).
#   2. Agrega al final de mosquitto.conf:
#        listener 1883 0.0.0.0   -> escuchar en todas las redes del PC, no solo en 127.0.0.1
#        allow_anonymous true    -> aceptar clientes sin usuario/clave (prototipo)
#   3. Crea una regla en el Firewall de Windows que permite el puerto TCP 1883
#      solo en redes PRIVADAS (como tu hotspot).
#   4. Reinicia el servicio de Mosquitto para aplicar los cambios.
#
# (Este archivo no usa tildes a proposito: Windows PowerShell 5.1 las muestra mal.)

$ErrorActionPreference = "Stop"
$conf = "C:\Program Files\mosquitto\mosquitto.conf"
$respaldo = "$conf.respaldo"
$regla = "Mosquitto MQTT (proyecto RFID)"

# 0. Comprobar permisos de administrador
$esAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $esAdmin) {
    Write-Host "ERROR: abre PowerShell como administrador y vuelve a ejecutar este script." -ForegroundColor Red
    exit 1
}

# 1. Copia de seguridad
if (-not (Test-Path $respaldo)) {
    Copy-Item $conf $respaldo
    Write-Host "[1/4] Copia de seguridad creada: $respaldo"
} else {
    Write-Host "[1/4] La copia de seguridad ya existia, no se modifica."
}

# 2. Configuracion de red de Mosquitto (solo si no se agrego antes)
$contenido = Get-Content $conf -Raw
if ($contenido -match "(?m)^\s*listener\s+1883") {
    Write-Host "[2/4] mosquitto.conf ya tenia 'listener 1883', no se modifica."
} else {
    Add-Content -Path $conf -Encoding ASCII -Value @"

# --- Agregado para el proyecto de control de acceso RFID ---
listener 1883 0.0.0.0
allow_anonymous true
"@
    Write-Host "[2/4] mosquitto.conf actualizado."
}

# 3. Regla del firewall
if (Get-NetFirewallRule -DisplayName $regla -ErrorAction SilentlyContinue) {
    Write-Host "[3/4] La regla del firewall ya existia."
} else {
    New-NetFirewallRule -DisplayName $regla -Direction Inbound -Protocol TCP `
        -LocalPort 1883 -Action Allow -Profile Private | Out-Null
    Write-Host "[3/4] Regla del firewall creada (puerto 1883, redes privadas)."
}

# 4. Reiniciar Mosquitto
Restart-Service mosquitto
Start-Sleep -Seconds 2
Write-Host "[4/4] Mosquitto reiniciado. Estado:" (Get-Service mosquitto).Status
Write-Host ""
Write-Host "Puertos en escucha (debe aparecer 0.0.0.0:1883):"
netstat -ano | Select-String "LISTENING" | Select-String ":1883"
