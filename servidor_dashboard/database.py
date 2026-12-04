"""
database.py - Conexión con SQLite y todas las consultas del proyecto.

La idea es que app.py nunca escriba SQL directamente: solo llama a
estas funciones. Así, si algo falla con la base de datos, se busca aquí.
"""

import os
import sqlite3

from flask import current_app, g


# ---------------------------------------------------------------------------
# Conexión
# ---------------------------------------------------------------------------

def obtener_db():
    """Devuelve la conexión a la BD de la petición actual (la crea si no existe).

    'g' es un objeto de Flask que dura lo que dura una petición web,
    así reutilizamos la misma conexión dentro de una misma petición.
    """
    if "db" not in g:
        g.db = sqlite3.connect(current_app.config["DATABASE"])
        # Row permite leer columnas por nombre: fila["nombre"]
        g.db.row_factory = sqlite3.Row
    return g.db


def cerrar_db(error=None):
    """Cierra la conexión al terminar cada petición."""
    db = g.pop("db", None)
    if db is not None:
        db.close()


def iniciar_db(app):
    """Crea la carpeta 'instance' y las tablas (si no existen)."""
    os.makedirs(app.instance_path, exist_ok=True)
    app.teardown_appcontext(cerrar_db)

    with app.app_context():
        db = obtener_db()
        with app.open_resource("schema.sql") as archivo:
            db.executescript(archivo.read().decode("utf-8"))

        # Migración: si la tabla 'accesos' se creó antes de existir la columna
        # 'origen', se la agregamos sin borrar nada.
        columnas = [c["name"] for c in db.execute("PRAGMA table_info(accesos)")]
        if "origen" not in columnas:
            db.execute("ALTER TABLE accesos ADD COLUMN origen TEXT NOT NULL DEFAULT 'esp32'")

        db.commit()


# ---------------------------------------------------------------------------
# Usuarios
# ---------------------------------------------------------------------------

def listar_usuarios():
    return obtener_db().execute(
        "SELECT * FROM usuarios ORDER BY nombre"
    ).fetchall()


def obtener_usuario(usuario_id):
    return obtener_db().execute(
        "SELECT * FROM usuarios WHERE id = ?", (usuario_id,)
    ).fetchone()


def buscar_por_uid(uid):
    return obtener_db().execute(
        "SELECT * FROM usuarios WHERE uid = ?", (uid,)
    ).fetchone()


def crear_usuario(nombre, uid, rol):
    db = obtener_db()
    # Los "?" evitan inyección SQL: SQLite inserta los valores de forma segura.
    db.execute(
        "INSERT INTO usuarios (nombre, uid, rol) VALUES (?, ?, ?)",
        (nombre, uid, rol),
    )
    db.commit()


def actualizar_usuario(usuario_id, nombre, uid, rol):
    db = obtener_db()
    db.execute(
        "UPDATE usuarios SET nombre = ?, uid = ?, rol = ? WHERE id = ?",
        (nombre, uid, rol, usuario_id),
    )
    db.commit()


def cambiar_estado(usuario_id):
    """Activa un usuario desactivado o desactiva uno activo."""
    db = obtener_db()
    db.execute(
        "UPDATE usuarios SET activo = 1 - activo WHERE id = ?", (usuario_id,)
    )
    db.commit()


def eliminar_usuario(usuario_id):
    db = obtener_db()
    db.execute("DELETE FROM usuarios WHERE id = ?", (usuario_id,))
    db.commit()


# ---------------------------------------------------------------------------
# Resumen para la página de Inicio
# ---------------------------------------------------------------------------

def obtener_resumen():
    db = obtener_db()

    def contar(sql):
        return db.execute(sql).fetchone()[0]

    return {
        "usuarios": contar("SELECT COUNT(*) FROM usuarios"),
        "usuarios_activos": contar("SELECT COUNT(*) FROM usuarios WHERE activo = 1"),
        "permitidos": contar("SELECT COUNT(*) FROM accesos WHERE resultado = 'permitido'"),
        "denegados": contar("SELECT COUNT(*) FROM accesos WHERE resultado = 'denegado'"),
        # Accesos que NO vienen del ESP32 (demostración o pruebas manuales)
        "no_reales": contar("SELECT COUNT(*) FROM accesos WHERE origen != 'esp32'"),
    }


def registrar_acceso(uid, nombre, resultado, motivo, origen="esp32"):
    """Guarda una lectura de tarjeta en el historial."""
    db = obtener_db()
    db.execute(
        "INSERT INTO accesos (uid, nombre_usuario, resultado, motivo, origen) "
        "VALUES (?, ?, ?, ?, ?)",
        (uid, nombre, resultado, motivo, origen),
    )
    db.commit()


# ---------------------------------------------------------------------------
# Historial de accesos
# ---------------------------------------------------------------------------

def listar_accesos(texto="", uid="", desde="", hasta="", resultado="", limite=500):
    """Devuelve los accesos más recientes que cumplen los filtros.

    Construimos el WHERE poco a poco: solo agregamos las condiciones
    de los filtros que el usuario llenó. Los valores siempre van con "?".
    """
    condiciones = []
    valores = []

    if texto:
        # Busca por nombre o por UID (LIKE con % = "contiene")
        condiciones.append("(nombre_usuario LIKE ? OR uid LIKE ?)")
        valores += [f"%{texto}%", f"%{uid}%"]

    if desde:
        condiciones.append("date(fecha_hora) >= ?")
        valores.append(desde)

    if hasta:
        condiciones.append("date(fecha_hora) <= ?")
        valores.append(hasta)

    if resultado in ("permitido", "denegado"):
        condiciones.append("resultado = ?")
        valores.append(resultado)

    sql = "SELECT * FROM accesos"
    if condiciones:
        sql += " WHERE " + " AND ".join(condiciones)
    sql += " ORDER BY fecha_hora DESC, id DESC LIMIT ?"
    valores.append(limite)

    return obtener_db().execute(sql, valores).fetchall()
