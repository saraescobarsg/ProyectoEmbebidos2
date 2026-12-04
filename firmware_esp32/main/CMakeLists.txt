# Componente "main": contiene nuestro codigo.
# Sin REQUIRES, el componente main puede usar todos los componentes de ESP-IDF.
# EMBED_TXTFILES mete estos archivos dentro del firmware (terminados en '\0'):
#   certs/ca.crt     -> autoridad que firmo el certificado de Mosquitto (TLS)
#   web/index.html   -> pagina del servidor web local del ESP32
idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "certs/ca.crt" "web/index.html")
