"""
mqtt_cliente.py - Conexión entre Flask y el broker MQTT (Mosquitto).

Qué hace:
  1. Se conecta a Mosquitto y se suscribe a los tópicos del ESP32.
  2. Cuando llega una LECTURA de tarjeta:
       - busca el UID en la base de datos,
       - decide si el acceso es permitido o denegado (y por qué),
       - guarda el acceso en el historial,
       - publica la RESPUESTA para que el ESP32 abra o no.
  3. Cuando llega un mensaje de ESTADO del ESP32, lo guarda en memoria
     para mostrarlo en Inicio y Configuración.
  4. Cuando llega el estado de la PUERTA (abriendo, abierta, cerrando...),
     lo guarda en memoria para mostrarlo en vivo en Inicio.
  5. Envía COMANDOS a la puerta desde el dashboard (mantener abierta /
     volver a modo normal).

paho-mqtt atiende los mensajes en un hilo (thread) aparte, así que el
servidor web sigue funcionando mientras tanto.
"""

import json
from datetime import datetime

import paho.mqtt.client as mqtt

import database as bd
from utilidades import normalizar_uid, uid_valido

# ---------------------------------------------------------------------------
# Tópicos (deben ser exactamente iguales en el firmware del ESP32)
# ---------------------------------------------------------------------------
TOPICO_LECTURA = "hospital/acceso/lectura"      # ESP32 -> Flask
TOPICO_RESPUESTA = "hospital/acceso/respuesta"  # Flask -> ESP32
TOPICO_ESTADO = "hospital/acceso/estado"        # ESP32 -> Flask
TOPICO_PUERTA = "hospital/acceso/puerta"        # ESP32 -> Flask (estado del motor)
TOPICO_COMANDO = "hospital/acceso/comando"      # Flask -> ESP32 (órdenes a la puerta)

# Órdenes que entiende el ESP32 en el tópico de comando
COMANDOS = ("mantener_abierta", "modo_normal")

# Estado en memoria. Solo contiene datos que realmente llegaron por MQTT.
estado = {
    "broker_conectado": False,  # ¿Flask está conectado a Mosquitto?
    "broker_host": None,
    "broker_puerto": None,
    "esp32": None,              # último mensaje de estado del ESP32 (None = nunca llegó)
    "ultima_lectura": None,     # hora de la última lectura recibida
    "puerta": None,             # último estado de la puerta (abriendo, abierta, ...)
    "ultimo_acceso": None,      # quién pasó la última tarjeta y qué se decidió
}

_cliente = None
_app = None


def ahora():
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


# ---------------------------------------------------------------------------
# Lógica de acceso
# ---------------------------------------------------------------------------

def decidir_acceso(uid):
    """Devuelve (resultado, nombre, rol, motivo) según la base de datos."""
    usuario = bd.buscar_por_uid(uid)

    if usuario is None:
        # UID de 4 bytes que empieza en 08 = UID aleatorio (celulares
        # Android, tarjetas bancarias): cambia en cada lectura.
        if len(uid) == 8 and uid.startswith("08"):
            return "denegado", None, None, "UID aleatorio (celular o tarjeta bancaria)"
        return "denegado", None, None, "Tarjeta no registrada"

    if not usuario["activo"]:
        return "denegado", usuario["nombre"], usuario["rol"], "Usuario desactivado"

    return "permitido", usuario["nombre"], usuario["rol"], None


def procesar_lectura(datos):
    """Atiende un mensaje del tópico de lectura y publica la respuesta."""
    uid = normalizar_uid(str(datos.get("uid", "")))

    # 'origen' solo lo envían las pruebas manuales ("prueba").
    # El ESP32 no lo envía, así que sus lecturas quedan como 'esp32'.
    origen = "prueba" if datos.get("origen") == "prueba" else "esp32"

    if uid_valido(uid):
        resultado, nombre, rol, motivo = decidir_acceso(uid)
    else:
        resultado, nombre, rol, motivo = "denegado", None, None, "UID con formato inválido"
        uid = uid[:20] or "VACIO"

    bd.registrar_acceso(uid, nombre, resultado, motivo, origen)
    estado["ultima_lectura"] = ahora()
    estado["ultimo_acceso"] = {
        "uid": uid,
        "resultado": resultado,
        "nombre": nombre,
        "rol": rol,
        "motivo": motivo,
        "hora": estado["ultima_lectura"],
    }

    respuesta = {
        "uid": uid,
        "resultado": resultado,
        "nombre": nombre or "",
        "rol": rol or "",
        "motivo": motivo or "",
    }
    # qos=1: el broker garantiza que el mensaje llegue al menos una vez
    _cliente.publish(TOPICO_RESPUESTA, json.dumps(respuesta, ensure_ascii=False), qos=1)
    print(f"[MQTT] Lectura {uid} ({origen}) -> {resultado.upper()} {motivo or ''}", flush=True)


def procesar_estado(datos):
    """Guarda en memoria lo que el ESP32 reporta sobre sí mismo."""
    datos["recibido"] = ahora()
    estado["esp32"] = datos
    print(f"[MQTT] Estado del ESP32: {datos.get('estado')}", flush=True)


def procesar_puerta(datos):
    """Guarda el último estado de la puerta que reporta el ESP32."""
    datos["recibido"] = ahora()
    estado["puerta"] = datos
    print(f"[MQTT] Puerta: {datos.get('estado')} "
          f"(perfil {datos.get('perfil')}, fija={datos.get('fija')})", flush=True)


def enviar_comando(accion):
    """Publica una orden para la puerta. Devuelve True si se pudo enviar."""
    if accion not in COMANDOS or _cliente is None or not estado["broker_conectado"]:
        return False
    # No se retiene (retain=False): si el ESP32 está apagado, al volver
    # no debe ejecutar una orden vieja.
    info = _cliente.publish(TOPICO_COMANDO, json.dumps({"accion": accion}), qos=1)
    print(f"[MQTT] Comando enviado a la puerta: {accion}", flush=True)
    return info.rc == mqtt.MQTT_ERR_SUCCESS


# ---------------------------------------------------------------------------
# Funciones que paho-mqtt llama automáticamente ("callbacks")
# ---------------------------------------------------------------------------

def _al_conectar(cliente, userdata, flags, codigo, propiedades):
    if codigo.is_failure:
        print(f"[MQTT] No se pudo conectar al broker: {codigo}", flush=True)
        return
    estado["broker_conectado"] = True
    # Nos suscribimos aquí: si se pierde la conexión y vuelve,
    # la suscripción se renueva sola.
    cliente.subscribe([(TOPICO_LECTURA, 1), (TOPICO_ESTADO, 1), (TOPICO_PUERTA, 1)])
    print(f"[MQTT] Conectado a {estado['broker_host']}:{estado['broker_puerto']}", flush=True)


def _al_desconectar(cliente, userdata, flags, codigo, propiedades):
    estado["broker_conectado"] = False
    print("[MQTT] Desconectado del broker (reintentando...)", flush=True)


def _al_recibir(cliente, userdata, mensaje):
    texto = mensaje.payload.decode("utf-8", errors="replace").strip()
    if not texto:
        return  # mensaje vacío (por ejemplo, al borrar un mensaje retenido)

    try:
        datos = json.loads(texto)
        if not isinstance(datos, dict):
            raise ValueError("se esperaba un objeto JSON")
    except ValueError as error:
        print(f"[MQTT] Mensaje ignorado en {mensaje.topic}: no es JSON válido ({error})", flush=True)
        return

    # Las funciones de la base de datos necesitan el "contexto" de Flask
    with _app.app_context():
        if mensaje.topic == TOPICO_LECTURA:
            procesar_lectura(datos)
        elif mensaje.topic == TOPICO_ESTADO:
            procesar_estado(datos)
        elif mensaje.topic == TOPICO_PUERTA:
            procesar_puerta(datos)


# ---------------------------------------------------------------------------
# Arranque
# ---------------------------------------------------------------------------

def iniciar(app):
    """Crea el cliente MQTT y lo deja corriendo en segundo plano."""
    global _cliente, _app
    _app = app
    estado["broker_host"] = app.config["MQTT_HOST"]
    estado["broker_puerto"] = app.config["MQTT_PORT"]

    _cliente = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=app.config["MQTT_CLIENT_ID"])
    _cliente.on_connect = _al_conectar
    _cliente.on_disconnect = _al_desconectar
    _cliente.on_message = _al_recibir

    # connect_async + loop_start: no bloquea el arranque de Flask y
    # reintenta solo si Mosquitto todavía no está disponible.
    _cliente.connect_async(app.config["MQTT_HOST"], app.config["MQTT_PORT"], keepalive=30)
    _cliente.loop_start()
