"""
app.py - Servidor web del dashboard de control de acceso RFID.

Etapa 2: dashboard + SQLite + comunicación MQTT con el ESP32.

Para ejecutarlo (Mosquitto debe estar corriendo):
    python app.py
y luego abrir http://127.0.0.1:5000 en el navegador.
"""

import os
import socket
import sqlite3

from flask import Flask, flash, jsonify, redirect, render_template, request, url_for

import database as bd
import mqtt_cliente
from utilidades import normalizar_uid, uid_valido

# Modo de desarrollo (recarga automática y errores detallados)
DEBUG = True

# ---------------------------------------------------------------------------
# Configuración de la aplicación
# ---------------------------------------------------------------------------
app = Flask(__name__)

# Broker MQTT: Mosquitto corre en este mismo PC
app.config["MQTT_HOST"] = "127.0.0.1"  # IPv4 explícito (Mosquitto escuchará en 0.0.0.0)
app.config["MQTT_PORT"] = 1883  # sin cifrar, pero solo dentro de este PC (127.0.0.1);
                                # el ESP32 usa el puerto 8883 con TLS
app.config["MQTT_CLIENT_ID"] = "dashboard-flask"  # nombre único de este cliente en el broker

# SECRET_KEY la usa Flask para los mensajes "flash" (avisos de éxito/error).
# Esta clave sirve solo para desarrollo local; en un servidor real se cambia.
app.config["SECRET_KEY"] = "clave-solo-para-desarrollo"

# La base de datos se guarda en la carpeta "instance" del proyecto.
app.config["DATABASE"] = os.path.join(app.instance_path, "rfid.db")

# Crea las tablas al iniciar (si ya existen, no las toca).
bd.iniciar_db(app)

# Roles permitidos (contexto hospitalario). Puedes agregar o quitar roles aquí.
# Ojo: si quitas un rol que ya tienen usuarios guardados, tendrás que
# cambiárselo al editarlos (la validación ya no lo aceptará).
ROLES = [
    "Administrador",
    "Doctor",
    "Enfermería",
    "Paciente",
    "Visitante",
    "Servicios generales",
    "Personal administrativo",
]


# ---------------------------------------------------------------------------
# Datos disponibles en TODAS las plantillas
# ---------------------------------------------------------------------------

@app.context_processor
def datos_globales():
    """Agrega la variable 'mqtt' (estado del broker y del ESP32) a todas las páginas."""
    return {
        "mqtt": mqtt_cliente.estado,
        "topicos": {
            "lectura": mqtt_cliente.TOPICO_LECTURA,
            "respuesta": mqtt_cliente.TOPICO_RESPUESTA,
            "estado": mqtt_cliente.TOPICO_ESTADO,
            "puerta": mqtt_cliente.TOPICO_PUERTA,
            "comando": mqtt_cliente.TOPICO_COMANDO,
        },
    }


# ---------------------------------------------------------------------------
# Funciones de ayuda para el UID
# (normalizar_uid y uid_valido están en utilidades.py)
# ---------------------------------------------------------------------------

@app.template_filter("uid_formato")
def uid_formato(uid):
    """Filtro para las plantillas: 'A1B2C3D4' -> 'A1 B2 C3 D4' (más fácil de leer)."""
    return " ".join(uid[i:i + 2] for i in range(0, len(uid), 2))


def validar_usuario(nombre, uid, rol, id_actual=None):
    """Revisa los datos del formulario y devuelve una lista de errores (vacía si todo está bien).

    id_actual se usa al editar, para que el usuario no choque consigo mismo
    al comprobar si el UID ya existe.
    """
    errores = []

    if len(nombre) < 3:
        errores.append("El nombre debe tener al menos 3 caracteres.")

    if not uid_valido(uid):
        errores.append("El UID debe tener 8, 14 o 20 caracteres hexadecimales "
                       "(0-9, A-F). Ejemplo: A1 B2 C3 D4.")
    else:
        existente = bd.buscar_por_uid(uid)
        if existente and existente["id"] != id_actual:
            errores.append(f"El UID {uid_formato(uid)} ya está asignado a "
                           f"{existente['nombre']}.")

    if rol not in ROLES:
        errores.append("Selecciona un rol válido.")

    return errores


def leer_formulario():
    """Lee y limpia los campos enviados desde el formulario de usuario."""
    return {
        "nombre": " ".join(request.form.get("nombre", "").split()),  # quita espacios extra
        "uid": normalizar_uid(request.form.get("uid", "")),
        "rol": request.form.get("rol", ""),
    }


# ---------------------------------------------------------------------------
# Páginas
# ---------------------------------------------------------------------------

@app.route("/")
def inicio():
    """Página principal con el resumen del sistema."""
    return render_template("inicio.html", resumen=bd.obtener_resumen())


@app.route("/api/estado")
def api_estado():
    """Estado en vivo (puerta + último acceso) en JSON.

    La página de Inicio lo consulta cada segundo con JavaScript para
    actualizar el panel de la puerta sin recargar la página.
    """
    esp = mqtt_cliente.estado["esp32"]
    return jsonify({
        "broker_conectado": mqtt_cliente.estado["broker_conectado"],
        "esp32_en_linea": bool(esp and esp.get("estado") == "en_linea"),
        "puerta": mqtt_cliente.estado["puerta"],
        "ultimo_acceso": mqtt_cliente.estado["ultimo_acceso"],
    })


@app.route("/puerta/<accion>", methods=["POST"])
def puerta_comando(accion):
    """Botones del dashboard: mantener la puerta abierta o volver a modo normal."""
    if accion not in mqtt_cliente.COMANDOS:
        flash("Orden desconocida para la puerta.", "error")
    elif mqtt_cliente.enviar_comando(accion):
        if accion == "mantener_abierta":
            flash("Orden enviada: la puerta se abre y queda abierta.", "exito")
        else:
            flash("Orden enviada: la puerta vuelve a modo normal y se cierra.", "exito")
    else:
        flash("No se pudo enviar la orden: el servidor no está conectado al broker MQTT.",
              "error")
    return redirect(url_for("inicio"))


@app.route("/usuarios")
def usuarios():
    """Lista de usuarios + formulario de registro."""
    return render_template("usuarios.html", usuarios=bd.listar_usuarios(),
                           roles=ROLES, form={})


@app.route("/usuarios/nuevo", methods=["POST"])
def usuario_nuevo():
    """Recibe el formulario de registro."""
    datos = leer_formulario()
    errores = validar_usuario(**datos)

    if not errores:
        try:
            bd.crear_usuario(**datos)
            flash(f"Usuario {datos['nombre']} registrado correctamente.", "exito")
            # Redirigir después de un POST evita que al recargar (F5)
            # el navegador vuelva a enviar el formulario.
            return redirect(url_for("usuarios"))
        except sqlite3.IntegrityError:
            # Segunda barrera: la restricción UNIQUE de la base de datos.
            errores.append("Ese UID ya está registrado.")

    for error in errores:
        flash(error, "error")
    # Volvemos a mostrar la página con lo que el usuario escribió.
    return render_template("usuarios.html", usuarios=bd.listar_usuarios(),
                           roles=ROLES, form=datos), 400


@app.route("/usuarios/<int:usuario_id>/editar", methods=["GET", "POST"])
def usuario_editar(usuario_id):
    """Muestra (GET) y guarda (POST) el formulario de edición."""
    usuario = bd.obtener_usuario(usuario_id)
    if usuario is None:
        flash("El usuario no existe.", "error")
        return redirect(url_for("usuarios"))

    if request.method == "POST":
        datos = leer_formulario()
        errores = validar_usuario(**datos, id_actual=usuario_id)
        if not errores:
            try:
                bd.actualizar_usuario(usuario_id, **datos)
                flash("Cambios guardados.", "exito")
                return redirect(url_for("usuarios"))
            except sqlite3.IntegrityError:
                errores.append("Ese UID ya está registrado.")
        for error in errores:
            flash(error, "error")
        return render_template("editar_usuario.html", usuario=usuario,
                               roles=ROLES, form=datos), 400

    # GET: rellenamos el formulario con los datos actuales
    return render_template("editar_usuario.html", usuario=usuario, roles=ROLES,
                           form=dict(usuario))


@app.route("/usuarios/<int:usuario_id>/estado", methods=["POST"])
def usuario_estado(usuario_id):
    """Activa o desactiva un usuario."""
    usuario = bd.obtener_usuario(usuario_id)
    if usuario:
        bd.cambiar_estado(usuario_id)
        accion = "desactivado" if usuario["activo"] else "activado"
        flash(f"Usuario {usuario['nombre']} {accion}.", "exito")
    return redirect(url_for("usuarios"))


@app.route("/usuarios/<int:usuario_id>/eliminar", methods=["POST"])
def usuario_eliminar(usuario_id):
    """Elimina un usuario. Su historial de accesos se conserva."""
    usuario = bd.obtener_usuario(usuario_id)
    if usuario:
        bd.eliminar_usuario(usuario_id)
        flash(f"Usuario {usuario['nombre']} eliminado.", "exito")
    return redirect(url_for("usuarios"))


@app.template_filter("fecha_formato")
def fecha_formato(fecha_hora):
    """'2026-11-19 19:20:15' -> '19/11/2026 19:20:15' (formato local)."""
    fecha, _, hora = fecha_hora.partition(" ")
    anio, mes, dia = fecha.split("-")
    return f"{dia}/{mes}/{anio} {hora}"


@app.route("/historial")
def historial():
    """Historial de accesos con filtros.

    Los filtros llegan por la URL (método GET), por ejemplo:
    /historial?usuario=ana&resultado=denegado
    Así se puede recargar o compartir la búsqueda.
    """
    filtros = {
        "usuario": request.args.get("usuario", "").strip(),
        "desde": request.args.get("desde", ""),
        "hasta": request.args.get("hasta", ""),
        "resultado": request.args.get("resultado", ""),
    }

    accesos = bd.listar_accesos(
        texto=filtros["usuario"],
        uid=normalizar_uid(filtros["usuario"]),  # para buscar "b3 8c" como "B38C"
        desde=filtros["desde"],
        hasta=filtros["hasta"],
        resultado=filtros["resultado"],
    )
    hay_filtros = any(filtros.values())

    return render_template("historial.html", accesos=accesos,
                           filtros=filtros, hay_filtros=hay_filtros)


def ip_de_este_pc():
    """Devuelve la IP de este PC en la red (la que debe usar el ESP32).

    Truco: "conectar" un socket UDP no envía ningún paquete, pero hace que
    Windows elija la interfaz de red de salida; luego leemos su IP.
    """
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 80))  # dirección reservada de ejemplo; no se envía nada
            return s.getsockname()[0]
    except OSError:
        return None  # sin red


@app.route("/configuracion")
def configuracion():
    """Estado del broker MQTT, información del ESP32 y parámetros de comunicación."""
    return render_template("configuracion.html", ip_pc=ip_de_este_pc())


# ---------------------------------------------------------------------------
# Punto de entrada: este bloque solo se ejecuta al correr "python app.py".
# debug=True reinicia el servidor solo cuando guardas cambios y muestra
# errores detallados. Úsalo solo en desarrollo, nunca en producción.
# ---------------------------------------------------------------------------
if __name__ == "__main__":
    # En modo debug, Flask arranca DOS procesos: uno vigila los archivos y
    # otro atiende las páginas (este tiene WERKZEUG_RUN_MAIN = "true").
    # Iniciamos MQTT solo en el segundo, para no procesar cada lectura dos veces.
    if not DEBUG or os.environ.get("WERKZEUG_RUN_MAIN") == "true":
        mqtt_cliente.iniciar(app)

    app.run(debug=DEBUG)
