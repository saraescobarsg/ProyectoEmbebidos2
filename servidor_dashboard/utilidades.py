"""
utilidades.py - Funciones pequeñas que usan varios archivos (app.py y mqtt_cliente.py).
"""


def normalizar_uid(texto):
    """Deja el UID en un formato único: sin espacios ni separadores y en mayúsculas.

    Así "a1 b2 c3 d4", "A1:B2:C3:D4" y "A1B2C3D4" se guardan igual
    y no se puede registrar la misma tarjeta escribiéndola distinto.
    """
    for separador in (" ", ":", "-"):
        texto = texto.replace(separador, "")
    return texto.upper()


def uid_valido(uid):
    """Un UID de MIFARE tiene 4, 7 o 10 bytes = 8, 14 o 20 caracteres hexadecimales."""
    if len(uid) not in (8, 14, 20):
        return False
    return all(c in "0123456789ABCDEF" for c in uid)
