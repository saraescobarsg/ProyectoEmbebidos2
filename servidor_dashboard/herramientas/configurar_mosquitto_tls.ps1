# configurar_mosquitto_tls.ps1
# Activa MQTT cifrado (TLS) en Mosquitto para el ESP32.
# DEBE ejecutarse en una PowerShell abierta como ADMINISTRADOR.
#
# Que hace:
#   1. Copia los certificados de herramientas\certs a C:\ProgramData\mosquitto\certs
#      (ca.crt = autoridad del proyecto, servidor.crt / servidor.key = de Mosquitto).
#   2. Deja mosquitto.conf asi:
#        listener 1883 127.0.0.1  -> SIN cifrar, solo para el dashboard Flask de este PC
#        listener 8883 0.0.0.0    -> CON TLS, para el ESP32 por la red
#   3. Firewall: abre 8883 (solo redes privadas) y desactiva la regla vieja del 1883.
#   4. Reinicia Mosquitto y prueba una conexion TLS verificando el certificado.
#   Si Mosquitto no arranca con la configuracion nueva, vuelve a la anterior.
#
# (Este archivo no usa tildes a proposito: Windows PowerShell 5.1 las muestra mal.)

$ErrorActionPreference = "Stop"
$conf      = "C:\Program Files\mosquitto\mosquitto.conf"
$respaldo  = "$conf.respaldo"          # el original de Mosquitto (lo creo el script anterior)
$antes     = "$conf.antes_de_tls"      # copia de como estaba justo antes de este script
$origen    = Join-Path $PSScriptRoot "certs"
$destino   = "C:\ProgramData\mosquitto\certs"
$reglaVieja = "Mosquitto MQTT (proyecto RFID)"
$reglaTls   = "Mosquitto MQTT TLS (proyecto RFID)"

$esAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $esAdmin) {
    Write-Host "ERROR: abre PowerShell como administrador y vuelve a ejecutar este script." -ForegroundColor Red
    exit 1
}

# 1. Certificados
foreach ($archivo in "ca.crt", "servidor.crt", "servidor.key") {
    if (-not (Test-Path (Join-Path $origen $archivo))) {
        Write-Host "ERROR: falta $origen\$archivo" -ForegroundColor Red
        exit 1
    }
}
New-Item -ItemType Directory -Force $destino | Out-Null
Copy-Item (Join-Path $origen "ca.crt")       $destino -Force
Copy-Item (Join-Path $origen "servidor.crt") $destino -Force
Copy-Item (Join-Path $origen "servidor.key") $destino -Force
# La clave privada solo la pueden leer el sistema (servicio de Mosquitto) y los administradores
# (se usan los SID para que funcione en Windows en espanol o en ingles)
icacls "$destino\servidor.key" /inheritance:r /grant:r "*S-1-5-18:R" "*S-1-5-32-544:F" | Out-Null
Write-Host "[1/4] Certificados copiados a $destino"

# 2. mosquitto.conf
Copy-Item $conf $antes -Force
if (Test-Path $respaldo) {
    $base = Get-Content $respaldo -Raw
} else {
    # Sin respaldo: usar el actual quitando las lineas que agregamos antes
    $base = (Get-Content $conf | Where-Object {
        $_ -notmatch '^\s*(listener|allow_anonymous|cafile|certfile|keyfile|tls_version)\b' -and
        $_ -notmatch 'proyecto de control de acceso RFID'
    }) -join "`r`n"
}
$bloque = @"

# --- Proyecto control de acceso RFID (con TLS) ---
# 1883 SIN cifrar: solo accesible desde este mismo PC (dashboard Flask)
listener 1883 127.0.0.1
# 8883 CON TLS: para el ESP32 por la red
listener 8883 0.0.0.0
cafile $destino\ca.crt
certfile $destino\servidor.crt
keyfile $destino\servidor.key
tls_version tlsv1.2
allow_anonymous true
"@
Set-Content -Path $conf -Encoding ASCII -Value ($base.TrimEnd() + "`r`n" + $bloque)
Write-Host "[2/4] mosquitto.conf actualizado (copia anterior: $antes)"

# 3. Firewall
if (-not (Get-NetFirewallRule -DisplayName $reglaTls -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -DisplayName $reglaTls -Direction Inbound -Protocol TCP `
        -LocalPort 8883 -Action Allow -Profile Private | Out-Null
}
if (Get-NetFirewallRule -DisplayName $reglaVieja -ErrorAction SilentlyContinue) {
    Disable-NetFirewallRule -DisplayName $reglaVieja
}
Write-Host "[3/4] Firewall: 8883 abierto en redes privadas; 1883 cerrado hacia la red."

# 4. Reiniciar y probar
try {
    Restart-Service mosquitto
    Start-Sleep -Seconds 2
    if ((Get-Service mosquitto).Status -ne "Running") { throw "Mosquitto no quedo corriendo" }
} catch {
    Write-Host "ERROR: Mosquitto no arranco con TLS ($_). Se restaura la configuracion anterior." -ForegroundColor Red
    Copy-Item $antes $conf -Force
    Restart-Service mosquitto
    exit 1
}
Write-Host "[4/4] Mosquitto reiniciado. Puertos en escucha:"
netstat -ano | Select-String "LISTENING" | Select-String ":1883 |:8883 "

Write-Host ""
Write-Host "Prueba TLS (verificando el certificado con ca.crt):"
& "C:\Program Files\mosquitto\mosquitto_pub.exe" -h 127.0.0.1 -p 8883 --cafile "$destino\ca.crt" `
    -t "hospital/prueba/tls" -m "ok" -d 2>&1 | Select-Object -First 3
if ($LASTEXITCODE -eq 0) {
    Write-Host "TLS OK: Mosquitto acepta conexiones cifradas y el certificado es valido." -ForegroundColor Green
} else {
    Write-Host "La prueba TLS fallo (codigo $LASTEXITCODE). Revisa el registro de Mosquitto." -ForegroundColor Red
}
