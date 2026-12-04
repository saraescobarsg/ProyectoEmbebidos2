"""
datos_demo.py - Carga o borra accesos de DEMOSTRACIÓN en el historial.

Sirve SOLO para probar los filtros del historial antes de tener el ESP32
conectado. Estos registros:
  - se guardan con origen = 'demo' (las lecturas reales usan 'esp32'),
  - aparecen en el dashboard con la etiqueta DEMO,
  - usan nombres que empiezan con "[DEMO]" y UIDs que empiezan con "DE".

Uso (con el entorno virtual activo, desde la carpeta del proyecto):
    python datos_demo.py cargar
    python datos_demo.py borrar

'borrar' también elimina las pruebas manuales por MQTT (origen = 'prueba').
No toca la tabla de usuarios ni los accesos reales del ESP32.
"""

import os
import sqlite3
import sys
from datetime import datetime, timedelta

RUTA_DB = os.path.join(os.path.dirname(__file__), "instance", "rfid.db")

# (hace_cuantos_dias, hora, nombre, uid, resultado, motivo)
ACCESOS_DEMO = [
    (0, "08:02:11", "[DEMO] Doctor de prueba",     "DE000001", "permitido", None),
    (0, "08:15:40", "[DEMO] Enfermera de prueba",  "DE000002", "permitido", None),
    (0, "09:30:05", None,                          "DE0000FF", "denegado",  "Tarjeta no registrada"),
    (1, "07:55:20", "[DEMO] Doctor de prueba",     "DE000001", "permitido", None),
    (1, "12:10:33", "[DEMO] Visitante de prueba",  "DE000003", "denegado",  "Usuario desactivado"),
    (1, "14:45:00", "[DEMO] Servicios de prueba",  "DE000004", "permitido", None),
    (2, "10:20:18", "[DEMO] Paciente de prueba",   "DE000005", "permitido", None),
    (3, "18:05:52", None,                          "DE0000EE", "denegado",  "Tarjeta no registrada"),
    (5, "06:59:59", "[DEMO] Enfermera de prueba",  "DE000002", "permitido", None),
    (6, "21:30:00", "[DEMO] Visitante de prueba",  "DE000003", "denegado",  "Usuario desactivado"),
]


def cargar(db):
    hoy = datetime.now().date()
    for dias, hora, nombre, uid, resultado, motivo in ACCESOS_DEMO:
        fecha_hora = f"{hoy - timedelta(days=dias)} {hora}"
        db.execute(
            "INSERT INTO accesos (fecha_hora, uid, nombre_usuario, resultado, motivo, origen) "
            "VALUES (?, ?, ?, ?, ?, 'demo')",
            (fecha_hora, uid, nombre, resultado, motivo),
        )
    db.commit()
    print(f"Se cargaron {len(ACCESOS_DEMO)} accesos de demostración.")


def borrar(db):
    # Borra los de demostración y los de pruebas manuales por MQTT
    cursor = db.execute("DELETE FROM accesos WHERE origen IN ('demo', 'prueba')")
    db.commit()
    print(f"Se borraron {cursor.rowcount} accesos de demostración/prueba.")


if __name__ == "__main__":
    if len(sys.argv) != 2 or sys.argv[1] not in ("cargar", "borrar"):
        print("Uso: python datos_demo.py cargar | borrar")
        sys.exit(1)

    if not os.path.exists(RUTA_DB):
        print("No existe la base de datos. Ejecuta primero 'python app.py' una vez.")
        sys.exit(1)

    conexion = sqlite3.connect(RUTA_DB)
    if sys.argv[1] == "cargar":
        cargar(conexion)
    else:
        borrar(conexion)
    conexion.close()
