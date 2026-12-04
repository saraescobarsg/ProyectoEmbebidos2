# Control de acceso RFID — Dashboard

Proyecto de Sistemas Embebidos II: ESP32 + lector RC522, backend Flask y SQLite.

## Cómo ejecutar (Windows, terminal de VS Code)

```powershell
cd embebidos_proyecto
.\venv\Scripts\Activate.ps1      # activar el entorno virtual
python app.py                    # iniciar el servidor
```

Luego abrir http://127.0.0.1:5000 en el navegador. Para detenerlo: `Ctrl + C`.

Si es la primera vez (o se borró la carpeta `venv`):

```powershell
python -m venv venv
.\venv\Scripts\Activate.ps1
pip install -r requirements.txt
```

## Etapas

- [x] 1.1 Esqueleto del dashboard (menú y páginas)
- [x] 1.2 Base de datos SQLite + administración de usuarios
- [x] 1.3 Historial de accesos con filtros
- [x] 1.4 Configuración (estado real vía MQTT)
- [x] 2 Comunicación MQTT (Flask ↔ Mosquitto)
- [ ] 3 ESP32 + lector RC522

## MQTT

- Broker: Mosquitto en este PC (`localhost:1883`), debe estar corriendo antes de `python app.py`.
- Tópicos:
  - `hospital/acceso/lectura`   ESP32 → servidor  `{"uid": "B38C5391"}`
  - `hospital/acceso/respuesta` servidor → ESP32  `{"uid", "resultado", "nombre", "rol", "motivo"}`
  - `hospital/acceso/estado`    ESP32 → servidor  `{"estado": "en_linea"|"desconectado", "dispositivo", "ip", "firmware", "rssi"}`
- Pruebas manuales sin ESP32: ver `pruebas_mqtt/LEEME.txt` (quedan marcadas como PRUEBA).
