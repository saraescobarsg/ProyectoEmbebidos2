/*
 * main.c - Control de acceso RFID (ESP32-S3 + RC522) conectado al dashboard.
 *
 * Flujo:
 *   1. Se conecta al Wi-Fi y al broker MQTT (Mosquitto en el PC).
 *   2. Publica su estado ("en_linea") para que el dashboard lo muestre.
 *   3. Cuando lee una tarjeta, publica el UID en hospital/acceso/lectura.
 *   4. Espera la respuesta del servidor (permitido / denegado + motivo).
 *   5. Si no hay conexion o el servidor no responde a tiempo -> DENEGADO
 *      (en control de acceso, ante la duda, la puerta queda cerrada).
 *
 *   6. Si el acceso es permitido, el motor (L298N + encoder) abre la puerta.
 *      El tiempo abierta y la velocidad de cierre dependen del rol:
 *      enfermeria y pacientes cierran mas lento y con mas tiempo.
 *      Si algo bloquea la puerta mientras cierra, vuelve a abrir.
 *
 * La parte del RC522 (SPI, registros, REQA, anticolision) es el codigo
 * original ya probado, sin cambios.
 *
 * Configuracion (Wi-Fi, IP del broker): menuconfig -> "Control de acceso RFID".
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include "led_strip.h"

#define FIRMWARE_VERSION "1.6.0"

// Topicos MQTT (deben coincidir con mqtt_cliente.py del servidor)
#define TOPICO_LECTURA   "hospital/acceso/lectura"
#define TOPICO_RESPUESTA "hospital/acceso/respuesta"
#define TOPICO_ESTADO    "hospital/acceso/estado"
#define TOPICO_PUERTA    "hospital/acceso/puerta"   // abriendo, abierta, ...
#define TOPICO_COMANDO   "hospital/acceso/comando"  // ordenes del dashboard

// Tiempo maximo esperando la respuesta del servidor
#define TIEMPO_ESPERA_MS 3000

// ===========================================================================
//  RC522 - codigo original (sin cambios)
// ===========================================================================

// Pines ya probados
#define RFID_MOSI GPIO_NUM_11
#define RFID_MISO GPIO_NUM_13
#define RFID_SCK  GPIO_NUM_12
#define RFID_CS   GPIO_NUM_10
#define RFID_RST  GPIO_NUM_9

// Registros del MFRC522
#define REG_COMMAND       0x01
#define REG_COM_IRQ       0x04
#define REG_DIV_IRQ       0x05
#define REG_ERROR         0x06
#define REG_FIFO_DATA     0x09
#define REG_FIFO_LEVEL    0x0A
#define REG_CONTROL       0x0C
#define REG_BIT_FRAMING   0x0D
#define REG_COLL          0x0E
#define REG_MODE          0x11
#define REG_TX_CONTROL    0x14
#define REG_TX_ASK        0x15
#define REG_CRC_RESULT_H  0x21
#define REG_CRC_RESULT_L  0x22
#define REG_T_MODE        0x2A
#define REG_T_PRESCALER   0x2B
#define REG_T_RELOAD_H    0x2C
#define REG_T_RELOAD_L    0x2D
#define REG_VERSION       0x37

#define CMD_IDLE          0x00
#define CMD_CALC_CRC      0x03
#define CMD_TRANSCEIVE    0x0C
#define CMD_SOFT_RESET    0x0F

static const char *TAG = "CONTROL_ACCESO";
static spi_device_handle_t rfid;

// Lectura de registro por SPI
static esp_err_t reg_read(uint8_t reg, uint8_t *value)
{
    uint8_t tx[2] = {
        (uint8_t)(0x80 | ((reg << 1) & 0x7E)),
        0x00
    };
    uint8_t rx[2] = {0};

    spi_transaction_t t = {
        .length = 16,
        .tx_buffer = tx,
        .rx_buffer = rx
    };

    esp_err_t err =
        spi_device_polling_transmit(rfid, &t);

    if (err == ESP_OK) {
        *value = rx[1];
    }
    return err;
}

// Escritura de registro por SPI
static esp_err_t reg_write(uint8_t reg, uint8_t value)
{
    uint8_t tx[2] = {
        (uint8_t)((reg << 1) & 0x7E),
        value
    };

    spi_transaction_t t = {
        .length = 16,
        .tx_buffer = tx
    };

    return spi_device_polling_transmit(rfid, &t);
}

#define CHECK(x) ESP_ERROR_CHECK(x)

// Configurar interfaz SPI
static void spi_init_rfid(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num = RFID_MOSI,
        .miso_io_num = RFID_MISO,
        .sclk_io_num = RFID_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 16
    };

    CHECK(spi_bus_initialize(
        SPI2_HOST, &bus, SPI_DMA_DISABLED));

    spi_device_interface_config_t device = {
        .clock_speed_hz = 1000000,
        .mode = 0,
        .spics_io_num = RFID_CS,
        .queue_size = 1
    };

    CHECK(spi_bus_add_device(
        SPI2_HOST, &device, &rfid));
}

// Reset por hardware: pulso bajo en el pin RST del RC522
static void rfid_reset_hw(void)
{
    gpio_set_level(RFID_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(RFID_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

// Configura los registros y activa la antena.
// Devuelve el VersionReg (0x91 o 0x92 en un RC522 que responde bien).
static uint8_t rfid_configurar(void)
{
    CHECK(reg_write(REG_COMMAND, CMD_SOFT_RESET));
    vTaskDelay(pdMS_TO_TICKS(50));

    // Configuracion recomendada del temporizador
    CHECK(reg_write(REG_T_MODE, 0x80));
    CHECK(reg_write(REG_T_PRESCALER, 0xA9));
    CHECK(reg_write(REG_T_RELOAD_H, 0x03));
    CHECK(reg_write(REG_T_RELOAD_L, 0xE8));

    CHECK(reg_write(REG_TX_ASK, 0x40));
    CHECK(reg_write(REG_MODE, 0x3D));

    uint8_t tx_ctrl = 0;
    CHECK(reg_read(REG_TX_CONTROL, &tx_ctrl));
    CHECK(reg_write(REG_TX_CONTROL, tx_ctrl | 0x03));

    uint8_t version = 0;
    CHECK(reg_read(REG_VERSION, &version));
    return version;
}

// Inicializar lector y activar antena
static void rfid_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << RFID_RST,
        .mode = GPIO_MODE_OUTPUT
    };

    CHECK(gpio_config(&io));

    rfid_reset_hw();
    spi_init_rfid();

    uint8_t version = rfid_configurar();

    ESP_LOGI(TAG, "RC522 VersionReg: 0x%02X", version);
    ESP_LOGI(TAG, "Antena RFID activada");
}

/*
 * Algunos RC522 (sobre todo clones) se "cuelgan" despues de un rato y
 * dejan de detectar tarjetas aunque el resto del sistema siga bien.
 * Por eso, cuando no hay tarjeta cerca, el lector se reinicia cada
 * pocos segundos. Tarda unos 110 ms y no se nota.
 */
static void rfid_reiniciar(void)
{
    rfid_reset_hw();
    uint8_t version = rfid_configurar();

    if (version == 0x00 || version == 0xFF) {
        ESP_LOGW(TAG, "El RC522 no responde (VersionReg 0x%02X): "
                      "revisar cables y alimentacion 3.3V", version);
    } else {
        ESP_LOGD(TAG, "RC522 reiniciado (VersionReg 0x%02X)", version);
    }
}

// Transmitir y recibir trama RFID
static bool rfid_transceive(
    const uint8_t *send,
    uint8_t send_len,
    uint8_t last_bits,
    uint8_t *receive,
    uint8_t *receive_len,
    uint8_t *valid_bits)
{
    uint8_t irq = 0;
    uint8_t error = 0;
    uint8_t count = 0;
    uint8_t control = 0;

    CHECK(reg_write(REG_COMMAND, CMD_IDLE));
    CHECK(reg_write(REG_COM_IRQ, 0x7F));
    CHECK(reg_write(REG_FIFO_LEVEL, 0x80));

    for (int i = 0; i < send_len; i++) {
        CHECK(reg_write(REG_FIFO_DATA, send[i]));
    }

    CHECK(reg_write(REG_BIT_FRAMING, last_bits & 0x07));
    CHECK(reg_write(REG_COMMAND, CMD_TRANSCEIVE));
    CHECK(reg_write(REG_BIT_FRAMING,
                    0x80 | (last_bits & 0x07)));

    bool finished = false;

    // Esperar respuesta hasta aproximadamente 30 ms
    for (int i = 0; i < 300; i++) {
        CHECK(reg_read(REG_COM_IRQ, &irq));

        if (irq & 0x30) {
            finished = true;
            break;
        }

        if (irq & 0x01) {
            break;
        }

        esp_rom_delay_us(100);
    }

    CHECK(reg_write(REG_BIT_FRAMING, 0x00));
    CHECK(reg_write(REG_COMMAND, CMD_IDLE));

    if (!finished) {
        return false;
    }

    CHECK(reg_read(REG_ERROR, &error));

    if (error & 0x13) {
        return false;
    }

    CHECK(reg_read(REG_FIFO_LEVEL, &count));
    CHECK(reg_read(REG_CONTROL, &control));

    if (count == 0 || count > *receive_len) {
        return false;
    }

    for (int i = 0; i < count; i++) {
        CHECK(reg_read(REG_FIFO_DATA, &receive[i]));
    }

    *receive_len = count;
    *valid_bits = control & 0x07;

    return true;
}

// Detectar tarjeta con REQA
static bool rfid_request(void)
{
    uint8_t command = 0x26;
    uint8_t response[2] = {0};
    uint8_t length = sizeof(response);
    uint8_t bits = 0;

    bool ok = rfid_transceive(
        &command, 1, 7,
        response, &length, &bits
    );

    return ok && length == 2 && bits == 0;
}

// Calcula el CRC_A (2 bytes) con el coprocesador del RC522.
// Se necesita para el comando SELECT.
static bool rfid_calcular_crc(const uint8_t *datos, uint8_t len,
                              uint8_t crc[2])
{
    CHECK(reg_write(REG_COMMAND, CMD_IDLE));
    CHECK(reg_write(REG_DIV_IRQ, 0x04));      // borrar aviso CRCIRq
    CHECK(reg_write(REG_FIFO_LEVEL, 0x80));   // vaciar FIFO

    for (int i = 0; i < len; i++) {
        CHECK(reg_write(REG_FIFO_DATA, datos[i]));
    }
    CHECK(reg_write(REG_COMMAND, CMD_CALC_CRC));

    // Esperar hasta ~5 ms a que termine
    for (int i = 0; i < 50; i++) {
        uint8_t irq = 0;
        CHECK(reg_read(REG_DIV_IRQ, &irq));
        if (irq & 0x04) {
            CHECK(reg_write(REG_COMMAND, CMD_IDLE));
            CHECK(reg_read(REG_CRC_RESULT_L, &crc[0]));
            CHECK(reg_read(REG_CRC_RESULT_H, &crc[1]));
            return true;
        }
        esp_rom_delay_us(100);
    }
    return false;
}

/*
 * Leer el UID completo (4, 7 o 10 bytes).
 *
 * Las tarjetas con UID largo lo entregan por partes ("niveles de cascada"):
 *   nivel 1 (0x93): 88 + 3 bytes  -> el 0x88 avisa que hay mas
 *   nivel 2 (0x95): 3 o 4 bytes mas
 *   nivel 3 (0x97): 4 bytes mas
 * En cada nivel: ANTICOLLISION pide 4 bytes + BCC, y SELECT los confirma
 * para que la tarjeta pase al nivel siguiente.
 */
static bool rfid_read_uid(uint8_t uid[10], uint8_t *uid_len)
{
    static const uint8_t SEL[3] = {0x93, 0x95, 0x97};
    uint8_t pos = 0;

    *uid_len = 0;

    for (int nivel = 0; nivel < 3; nivel++) {

        // ANTICOLLISION de este nivel
        uint8_t command[2] = {SEL[nivel], 0x20};
        uint8_t response[5] = {0};
        uint8_t length = sizeof(response);
        uint8_t bits = 0;

        bool ok = rfid_transceive(
            command, 2, 0,
            response, &length, &bits
        );

        if (!ok || length != 5 || bits != 0) {
            return false;
        }

        uint8_t bcc =
            response[0] ^ response[1] ^
            response[2] ^ response[3];

        if (bcc != response[4]) {
            ESP_LOGW(TAG, "BCC incorrecto");
            return false;
        }

        // 0x88 indica que el UID sigue en el siguiente nivel
        bool hay_mas = (response[0] == 0x88);

        if (!hay_mas) {
            memcpy(&uid[pos], response, 4);
            pos += 4;
            *uid_len = pos;
            return true;
        }

        if (nivel == 2) {
            return false;   // no existen UID de mas de 10 bytes
        }

        memcpy(&uid[pos], &response[1], 3);
        pos += 3;

        // SELECT de este nivel: SEL, 0x70, 4 bytes + BCC, CRC
        uint8_t select[9] = {SEL[nivel], 0x70};
        memcpy(&select[2], response, 5);

        if (!rfid_calcular_crc(select, 7, &select[7])) {
            return false;
        }

        uint8_t sak[3] = {0};    // SAK + 2 bytes de CRC
        length = sizeof(sak);

        ok = rfid_transceive(select, 9, 0, sak, &length, &bits);

        if (!ok || length != 3) {
            return false;
        }
    }

    return false;
}

// ===========================================================================
//  Wi-Fi
// ===========================================================================

static EventGroupHandle_t grupo_wifi;
#define WIFI_CONECTADO_BIT BIT0

static char ip_texto[16] = "0.0.0.0";   // IP que nos asigna el hotspot

// Esta funcion la llama ESP-IDF cuando pasa algo con el Wi-Fi
static void manejador_wifi(void *arg, esp_event_base_t base,
                           int32_t id, void *datos)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(grupo_wifi, WIFI_CONECTADO_BIT);
        ESP_LOGW(TAG, "Wi-Fi desconectado, reintentando...");
        esp_wifi_connect();

    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evento = (ip_event_got_ip_t *)datos;
        snprintf(ip_texto, sizeof(ip_texto), IPSTR,
                 IP2STR(&evento->ip_info.ip));
        ESP_LOGI(TAG, "Wi-Fi conectado. IP del ESP32: %s", ip_texto);
        xEventGroupSetBits(grupo_wifi, WIFI_CONECTADO_BIT);
    }
}

static void wifi_iniciar(void)
{
    grupo_wifi = xEventGroupCreate();

    CHECK(esp_netif_init());
    CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    CHECK(esp_wifi_init(&cfg));

    CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, manejador_wifi, NULL, NULL));
    CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, manejador_wifi, NULL, NULL));

    wifi_config_t wifi_cfg = {0};
    strlcpy((char *)wifi_cfg.sta.ssid, CONFIG_WIFI_SSID,
            sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, CONFIG_WIFI_PASSWORD,
            sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Conectando al Wi-Fi \"%s\"...", CONFIG_WIFI_SSID);
}

// ===========================================================================
//  MQTT
// ===========================================================================

static esp_mqtt_client_handle_t cliente_mqtt;
static volatile bool mqtt_conectado = false;

// Respuesta del servidor ya separada en campos
typedef struct {
    char uid[21];
    char resultado[16];
    char nombre[64];
    char rol[48];
    char motivo[64];
} respuesta_t;

// Cola para pasar respuestas desde la tarea de MQTT a la tarea principal
static QueueHandle_t cola_respuestas;

// Ordenes del dashboard para la puerta (definida en la parte del motor)
static void puerta_orden(const char *accion);

/*
 * Busca "clave": "valor" en un texto JSON sencillo y copia el valor.
 * Es suficiente para la respuesta del servidor, que siempre tiene
 * el mismo formato plano: {"uid": "...", "resultado": "...", ...}
 */
static bool json_texto(const char *json, const char *clave,
                       char *destino, size_t tam)
{
    char patron[32];
    snprintf(patron, sizeof(patron), "\"%s\"", clave);

    const char *p = strstr(json, patron);
    if (p == NULL) {
        return false;
    }
    p += strlen(patron);

    while (*p == ' ' || *p == ':') {   // saltar ": "
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;

    size_t i = 0;
    while (*p != '\0' && *p != '"' && i < tam - 1) {
        destino[i++] = *p++;
    }
    destino[i] = '\0';
    return true;
}

// Publica {"estado":"en_linea", ...} como mensaje RETENIDO:
// el broker lo guarda y se lo entrega al dashboard aunque se conecte despues.
static void publicar_estado_en_linea(void)
{
    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }

    char json[200];
    snprintf(json, sizeof(json),
             "{\"estado\":\"en_linea\",\"dispositivo\":\"%s\","
             "\"ip\":\"%s\",\"firmware\":\"%s\",\"rssi\":%d}",
             CONFIG_DISPOSITIVO_NOMBRE, ip_texto, FIRMWARE_VERSION, rssi);

    esp_mqtt_client_publish(cliente_mqtt, TOPICO_ESTADO, json, 0, 1, 1);
}

// Esta funcion la llama el cliente MQTT cuando pasa algo
static void manejador_mqtt(void *arg, esp_event_base_t base,
                           int32_t id, void *datos)
{
    esp_mqtt_event_handle_t evento = (esp_mqtt_event_handle_t)datos;

    switch ((esp_mqtt_event_id_t)id) {

    case MQTT_EVENT_CONNECTED:
        mqtt_conectado = true;
        ESP_LOGI(TAG, "Conectado al broker MQTT");
        esp_mqtt_client_subscribe(cliente_mqtt, TOPICO_RESPUESTA, 1);
        esp_mqtt_client_subscribe(cliente_mqtt, TOPICO_COMANDO, 1);
        publicar_estado_en_linea();
        break;

    case MQTT_EVENT_DISCONNECTED:
        mqtt_conectado = false;
        ESP_LOGW(TAG, "Desconectado del broker MQTT (reintentando...)");
        break;

    case MQTT_EVENT_DATA: {
        // Orden del dashboard para la puerta: {"accion": "mantener_abierta"}
        if (evento->topic_len == (int)strlen(TOPICO_COMANDO) &&
            strncmp(evento->topic, TOPICO_COMANDO, evento->topic_len) == 0) {
            char texto[128];
            int n = evento->data_len;
            if (n > (int)sizeof(texto) - 1) {
                n = sizeof(texto) - 1;
            }
            memcpy(texto, evento->data, n);
            texto[n] = '\0';

            char accion[32];
            if (json_texto(texto, "accion", accion, sizeof(accion))) {
                puerta_orden(accion);
            }
            break;
        }

        // Si no, solo nos interesa el topico de respuesta
        if (evento->topic_len != (int)strlen(TOPICO_RESPUESTA) ||
            strncmp(evento->topic, TOPICO_RESPUESTA, evento->topic_len) != 0) {
            break;
        }

        // Copiar el mensaje a un texto terminado en '\0'
        char texto[256];
        int n = evento->data_len;
        if (n > (int)sizeof(texto) - 1) {
            n = sizeof(texto) - 1;
        }
        memcpy(texto, evento->data, n);
        texto[n] = '\0';

        respuesta_t r = {0};
        if (json_texto(texto, "uid", r.uid, sizeof(r.uid)) &&
            json_texto(texto, "resultado", r.resultado, sizeof(r.resultado))) {
            json_texto(texto, "nombre", r.nombre, sizeof(r.nombre));
            json_texto(texto, "rol", r.rol, sizeof(r.rol));
            json_texto(texto, "motivo", r.motivo, sizeof(r.motivo));
            xQueueSend(cola_respuestas, &r, 0);
        } else {
            ESP_LOGW(TAG, "Respuesta del servidor con formato desconocido");
        }
        break;
    }

    default:
        break;
    }
}

static void mqtt_iniciar(void)
{
    // "Ultima voluntad": si el ESP32 se apaga o pierde la conexion,
    // el BROKER publica este mensaje por nosotros (unos 20 s despues).
    static char ultima_voluntad[96];
    snprintf(ultima_voluntad, sizeof(ultima_voluntad),
             "{\"estado\":\"desconectado\",\"dispositivo\":\"%s\"}",
             CONFIG_DISPOSITIVO_NOMBRE);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_MQTT_BROKER_URI,
        .credentials.client_id = CONFIG_DISPOSITIVO_NOMBRE,
        .session.keepalive = 15,
        .session.last_will = {
            .topic = TOPICO_ESTADO,
            .msg = ultima_voluntad,
            .qos = 1,
            .retain = 1,
        },
    };

    cliente_mqtt = esp_mqtt_client_init(&cfg);
    CHECK(esp_mqtt_client_register_event(
        cliente_mqtt, ESP_EVENT_ANY_ID, manejador_mqtt, NULL));
    CHECK(esp_mqtt_client_start(cliente_mqtt));

    ESP_LOGI(TAG, "Conectando al broker %s ...", CONFIG_MQTT_BROKER_URI);
}

// ===========================================================================
//  LEDs de resultado
// ===========================================================================

// Se usan dos indicadores a la vez:
//  1. LEDs externos en la protoboard:
//       GPIO 4 -> resistencia 220-330 ohm -> LED ROJO  (+) ; (-) a GND
//       GPIO 5 -> resistencia 220-330 ohm -> LED VERDE (+) ; (-) a GND
//  2. El LED RGB que ya viene en la placa ESP32-S3 (tipo WS2812).
//     Su pin se elige en menuconfig: normalmente GPIO 48 (DevKitC-1 v1.0
//     y clones) o GPIO 38 (DevKitC-1 v1.1).
#define LED_ROJO  GPIO_NUM_4
#define LED_VERDE GPIO_NUM_5

// Tiempo que queda encendido el LED despues de una lectura
#define TIEMPO_LED_MS 2000

// Brillo de 0 a 255 (el LED es muy brillante, con 40 basta)
#define BRILLO 40

static led_strip_handle_t led_rgb;

static void led_color(uint8_t rojo, uint8_t verde, uint8_t azul)
{
    led_strip_set_pixel(led_rgb, 0, rojo, verde, azul);
    led_strip_refresh(led_rgb);
}

static void led_apagar(void)
{
    led_strip_clear(led_rgb);
}

static void leds_iniciar(void)
{
    led_strip_config_t config_tira = {
        .strip_gpio_num = CONFIG_LED_RGB_GPIO,
        .max_leds = 1,
    };
    led_strip_rmt_config_t config_rmt = {
        .resolution_hz = 10 * 1000 * 1000,   // 10 MHz
    };
    CHECK(led_strip_new_rmt_device(&config_tira, &config_rmt, &led_rgb));

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << LED_ROJO) | (1ULL << LED_VERDE),
        .mode = GPIO_MODE_OUTPUT
    };
    CHECK(gpio_config(&io));

    // Prueba al arrancar: LED de la placa en azul y los dos LEDs
    // externos encendidos medio segundo. Si alguno no prende,
    // revisar su conexion (o el pin del LED RGB en menuconfig).
    led_color(0, 0, BRILLO);
    gpio_set_level(LED_ROJO, 1);
    gpio_set_level(LED_VERDE, 1);
    vTaskDelay(pdMS_TO_TICKS(500));
    led_apagar();
    gpio_set_level(LED_ROJO, 0);
    gpio_set_level(LED_VERDE, 0);
}

static void indicar_permitido(void)
{
    led_color(0, BRILLO, 0);   // verde en la placa
    gpio_set_level(LED_VERDE, 1);
    vTaskDelay(pdMS_TO_TICKS(TIEMPO_LED_MS));
    led_apagar();
    gpio_set_level(LED_VERDE, 0);
}

static void indicar_denegado(void)
{
    led_color(BRILLO, 0, 0);   // rojo en la placa
    gpio_set_level(LED_ROJO, 1);
    vTaskDelay(pdMS_TO_TICKS(TIEMPO_LED_MS));
    led_apagar();
    gpio_set_level(LED_ROJO, 0);
}

// ===========================================================================
//  Motor de la puerta (puente H L298N + motor con encoder)
// ===========================================================================
//
// Conexiones:
//   L298N ENA (sin el jumper) -> GPIO 17   (velocidad por PWM)
//   L298N IN1                 -> GPIO 15   (sentido)
//   L298N IN2                 -> GPIO 16   (sentido)
//   L298N OUT1 / OUT2         -> cables rojo / negro del motor
//   L298N 12V y GND           -> fuente de 12 V; GND unido al GND del ESP32
//   Encoder: azul -> 3V3 del ESP32 (no 5 V: el ESP32 no aguanta 5 V en
//            sus pines), verde -> GND, amarillo -> GPIO 6, blanco -> GPIO 7
//
// El encoder lo cuenta el periferico PCNT del ESP32 (por hardware, no se
// pierde ningun pulso). La posicion se mide en pulsos desde "cerrada".

#define MOTOR_ENA  GPIO_NUM_17
#define MOTOR_IN1  GPIO_NUM_15
#define MOTOR_IN2  GPIO_NUM_16
#define ENCODER_A  GPIO_NUM_6
#define ENCODER_B  GPIO_NUM_7

#define PWM_FRECUENCIA_HZ  10000
#define PWM_MAXIMO         1023          // resolucion de 10 bits

/*
 * Velocidades. El motor no se mueve por debajo de CONFIG_MOTOR_VEL_MINIMA
 * (% de PWM, menuconfig), asi que las velocidades se dan como "nivel"
 * de 0 a 100 DENTRO del rango util [minima .. 100 %]:
 *   nivel 0   = velocidad minima (lo mas lento que se puede mover)
 *   nivel 100 = 100 % del PWM
 */
#define NIVEL_APERTURA     85
#define NIVEL_CALIBRAR     15
#define NIVEL_LENTO        15
#define NIVEL_MEDIO        40
#define NIVEL_NORMAL       75
#define TIEMPO_RAMPA_MS    400           // arranque suave desde la minima

// Deteccion de atasco: si en VENTANA_ATASCO_MS el encoder avanza menos de
// PULSOS_MIN_ATASCO, y pasa VENTANAS_ATASCO veces seguidas, algo esta
// frenando la puerta (o llego al tope). Pedir varias ventanas seguidas
// evita falsas alarmas por un tironcito del motor.
#define CICLO_MS             20
#define VENTANA_ATASCO_MS    250
#define PULSOS_MIN_ATASCO    8
#define VENTANAS_ATASCO      3           // 3 x 250 ms = 0,75 s frenado
#define GRACIA_ARRANQUE_MS   800         // al arrancar aun va lento
#define TIEMPO_MAX_MOV_MS    15000       // seguridad: nunca mover mas que esto
#define TIEMPO_MAX_CALIB_MS  5000
#define MAX_REAPERTURAS      3           // obstaculos seguidos antes de parar

// Que tipo de mensaje llega por la cola de la puerta
enum {
    ORDEN_PERSONA = 0,       // tarjeta permitida (perfil segun el rol)
    ORDEN_MANTENER,          // dashboard: abrir y dejar abierta
    ORDEN_NORMAL,            // dashboard: volver a modo normal (cerrar)
};

typedef struct {
    char     nombre[24];
    uint32_t abierta_ms;     // cuanto tiempo se queda abierta
    uint8_t  vel_cierre;     // nivel 0..100 al cerrar (menos = mas lento)
    uint8_t  tipo;           // ORDEN_...
} perfil_puerta_t;

// true mientras el dashboard pida "mantener abierta"
static volatile bool mantener_abierta = false;

// Convierte un nivel 0..100 a % real de PWM dentro de [minima .. 100]
static int nivel_a_pwm(int nivel)
{
    return CONFIG_MOTOR_VEL_MINIMA +
           (100 - CONFIG_MOTOR_VEL_MINIMA) * nivel / 100;
}

typedef enum {
    MOV_LLEGO,          // llego a la posicion pedida
    MOV_ATASCO,         // el encoder dejo de contar: algo la frena
    MOV_INTERRUMPIDO,   // llego otra tarjeta mientras cerraba
    MOV_TIEMPO,         // se paso del tiempo maximo
} resultado_mov_t;

static pcnt_unit_handle_t encoder;
static QueueHandle_t cola_puerta;       // perfiles de quien va a pasar
static int posicion = 0;                // pulsos desde "cerrada"

/*
 * Perfil segun el rol que manda el servidor ("Enfermeria", "Paciente"...).
 * Se compara en minusculas y por una parte de la palabra para que no
 * importen las tildes ni las mayusculas.
 */
static perfil_puerta_t perfil_para_rol(const char *rol)
{
    char r[48];
    size_t i = 0;
    for (; rol[i] != '\0' && i < sizeof(r) - 1; i++) {
        r[i] = (char)tolower((unsigned char)rol[i]);
    }
    r[i] = '\0';

    if (strstr(r, "paciente"))  return (perfil_puerta_t){"paciente",   10000, NIVEL_LENTO, ORDEN_PERSONA};
    if (strstr(r, "enferm"))    return (perfil_puerta_t){"enfermeria",  8000, NIVEL_LENTO, ORDEN_PERSONA};
    if (strstr(r, "servicios")) return (perfil_puerta_t){"servicios",   7000, NIVEL_MEDIO, ORDEN_PERSONA};
    if (strstr(r, "visitante")) return (perfil_puerta_t){"visitante",   6000, NIVEL_MEDIO, ORDEN_PERSONA};
    // administrador, doctor, personal administrativo y cualquier otro
    return (perfil_puerta_t){"normal", 4000, NIVEL_NORMAL, ORDEN_PERSONA};
}

// Si pasan dos personas seguidas, se usa lo mas "lento" de las dos
static perfil_puerta_t perfil_combinar(perfil_puerta_t a, perfil_puerta_t b)
{
    perfil_puerta_t c = (b.vel_cierre < a.vel_cierre) ? b : a;
    c.abierta_ms = (a.abierta_ms > b.abierta_ms) ? a.abierta_ms : b.abierta_ms;
    return c;
}

static int encoder_leer(void)
{
    int cuenta = 0;
    pcnt_unit_get_count(encoder, &cuenta);
    return cuenta;
}

// sentido: +1 abrir, -1 cerrar. porcentaje: 0..100
static void motor_mover(int sentido, int porcentaje)
{
#ifdef CONFIG_MOTOR_INVERTIR
    sentido = -sentido;
#endif
    gpio_set_level(MOTOR_IN1, sentido > 0);
    gpio_set_level(MOTOR_IN2, sentido < 0);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0,
                  PWM_MAXIMO * porcentaje / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

// Freno: IN1 = IN2 = 0 con ENA activo pone el motor en corto y lo detiene
static void motor_frenar(void)
{
    gpio_set_level(MOTOR_IN1, 0);
    gpio_set_level(MOTOR_IN2, 0);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, PWM_MAXIMO);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void publicar_puerta(const char *estado, const char *perfil)
{
    ESP_LOGI(TAG, "Puerta: %s (perfil %s, posicion %d)",
             estado, perfil, posicion);

    if (!mqtt_conectado) {
        return;
    }
    char json[192];
    snprintf(json, sizeof(json),
             "{\"estado\":\"%s\",\"perfil\":\"%s\",\"posicion\":%d,"
             "\"fija\":%s,\"dispositivo\":\"%s\"}",
             estado, perfil, posicion,
             mantener_abierta ? "true" : "false",
             CONFIG_DISPOSITIVO_NOMBRE);
    esp_mqtt_client_publish(cliente_mqtt, TOPICO_PUERTA, json, 0, 0, 1);
}

// Llega desde MQTT: "mantener_abierta" o "modo_normal"
static void puerta_orden(const char *accion)
{
    perfil_puerta_t orden;

    if (strcmp(accion, "mantener_abierta") == 0) {
        mantener_abierta = true;
        orden = (perfil_puerta_t){"manual", 0, NIVEL_NORMAL, ORDEN_MANTENER};
    } else if (strcmp(accion, "modo_normal") == 0) {
        mantener_abierta = false;
        // Al volver a modo normal cierra 1,5 s despues
        orden = (perfil_puerta_t){"manual", 1500, NIVEL_NORMAL, ORDEN_NORMAL};
    } else {
        ESP_LOGW(TAG, "Orden desconocida del dashboard: %s", accion);
        return;
    }
    ESP_LOGW(TAG, "Orden del dashboard: %s", accion);
    xQueueSend(cola_puerta, &orden, 0);
}

/*
 * Mueve la puerta hasta 'objetivo' (en pulsos) con arranque suave.
 * Se detiene si llega, si se atasca, si se pasa del tiempo o (si es
 * interrumpible) si llega otra tarjeta; en ese caso deja el perfil
 * nuevo en *nuevo.
 *
 * Se usa el valor absoluto de los pulsos y el sentido de la orden, asi
 * que no importa si los cables amarillo y verde estan al reves.
 */
static resultado_mov_t mover_hasta(int objetivo, int nivel,
                                   uint32_t tiempo_max_ms,
                                   bool interrumpible,
                                   perfil_puerta_t *nuevo)
{
    int velocidad = nivel_a_pwm(nivel);
    int ventanas_lentas = 0;
    int sentido = (objetivo > posicion) ? 1 : -1;
    int pos_inicial = posicion;
    int cuenta_inicial = encoder_leer();
    int cuenta_ventana = cuenta_inicial;
    TickType_t t0 = xTaskGetTickCount();
    TickType_t t_ventana = t0;
    resultado_mov_t res;

    while (1) {
        TickType_t ahora = xTaskGetTickCount();
        uint32_t ms = pdTICKS_TO_MS(ahora - t0);
        int cuenta = encoder_leer();

        posicion = pos_inicial + sentido * abs(cuenta - cuenta_inicial);

        if ((sentido > 0 && posicion >= objetivo) ||
            (sentido < 0 && posicion <= objetivo)) {
            res = MOV_LLEGO;
            break;
        }
        if (interrumpible &&
            xQueueReceive(cola_puerta, nuevo, 0) == pdTRUE) {
            res = MOV_INTERRUMPIDO;
            break;
        }
        if (ms > tiempo_max_ms) {
            res = MOV_TIEMPO;
            break;
        }
        if (pdTICKS_TO_MS(ahora - t_ventana) >= VENTANA_ATASCO_MS) {
            int pulsos_ventana = abs(cuenta - cuenta_ventana);
            ESP_LOGD(TAG, "Motor: %d pulsos en %d ms (PWM %d%%)",
                     pulsos_ventana, VENTANA_ATASCO_MS, velocidad);

            if (ms > GRACIA_ARRANQUE_MS &&
                pulsos_ventana < PULSOS_MIN_ATASCO) {
                ventanas_lentas++;
            } else {
                ventanas_lentas = 0;
            }
            if (ventanas_lentas >= VENTANAS_ATASCO) {
                res = MOV_ATASCO;
                break;
            }
            cuenta_ventana = cuenta;
            t_ventana = ahora;
        }

        // Arranque suave: desde la velocidad minima hasta la pedida
        int vel = velocidad;
        if (ms < TIEMPO_RAMPA_MS) {
            vel = CONFIG_MOTOR_VEL_MINIMA +
                  (velocidad - CONFIG_MOTOR_VEL_MINIMA) * (int)ms /
                  TIEMPO_RAMPA_MS;
        }
        motor_mover(sentido, vel);
        vTaskDelay(pdMS_TO_TICKS(CICLO_MS));
    }

    motor_frenar();
    vTaskDelay(pdMS_TO_TICKS(100));      // contar lo que avanza al frenar
    int pulsos = abs(encoder_leer() - cuenta_inicial);
    posicion = pos_inicial + sentido * pulsos;

    static const char *texto[] = {"llego", "ATASCO", "interrumpido",
                                  "tiempo maximo"};
    ESP_LOGI(TAG, "Motor: %s, %d pulsos, posicion %d",
             texto[res], pulsos, posicion);

    if (res == MOV_ATASCO && pulsos < PULSOS_MIN_ATASCO) {
        ESP_LOGW(TAG, "El encoder no conto nada: revisar cables del "
                      "encoder (amarillo GPIO 6, blanco GPIO 7, azul 3V3) "
                      "y que la fuente de 12 V este encendida");
    }
    return res;
}

static void tarea_puerta(void *arg)
{
    // Calibracion: cerrar despacio hasta el tope = posicion 0
    ESP_LOGI(TAG, "Puerta: calibrando (cerrando despacio hasta el tope)");
    posicion = 0;
    resultado_mov_t r = mover_hasta(-100000, NIVEL_CALIBRAR,
                                    TIEMPO_MAX_CALIB_MS, false, NULL);
    if (r != MOV_ATASCO) {
        ESP_LOGW(TAG, "No se encontro tope al calibrar: se toma la "
                      "posicion actual como cerrada");
    }
    posicion = 0;
    publicar_puerta("cerrada", "-");

    perfil_puerta_t p, nuevo;

    while (1) {
        xQueueReceive(cola_puerta, &p, portMAX_DELAY);

        if (p.tipo == ORDEN_NORMAL) {
            // Ya esta cerrada: solo avisar al dashboard que no esta fija
            publicar_puerta("cerrada", "-");
            continue;
        }

        int reaperturas = 0;

        // Ciclo abrir -> esperar -> cerrar (se repite si hay que reabrir)
        while (1) {
            publicar_puerta("abriendo", p.nombre);
            r = mover_hasta(CONFIG_MOTOR_PULSOS_APERTURA, NIVEL_APERTURA,
                            TIEMPO_MAX_MOV_MS, false, NULL);
            if (r == MOV_ATASCO) {
                ESP_LOGW(TAG, "Algo frena la apertura: se queda donde llego");
            }
            publicar_puerta("abierta", p.nombre);

            // Esperar abierta. Si pasa otra tarjeta, el tiempo empieza de
            // nuevo. Si el dashboard la dejo fija, espera sin limite.
            while (1) {
                TickType_t espera = mantener_abierta
                                    ? portMAX_DELAY
                                    : pdMS_TO_TICKS(p.abierta_ms);
                if (xQueueReceive(cola_puerta, &nuevo, espera) != pdTRUE) {
                    break;      // se acabo el tiempo: a cerrar
                }
                if (nuevo.tipo == ORDEN_MANTENER) {
                    publicar_puerta("abierta", "manual");
                } else if (nuevo.tipo == ORDEN_NORMAL) {
                    p.abierta_ms = nuevo.abierta_ms;   // cierra en 1,5 s
                    publicar_puerta("abierta", p.nombre);
                } else {
                    p = perfil_combinar(p, nuevo);
                    ESP_LOGI(TAG, "Otra persona autorizada: se mantiene abierta");
                }
            }

            publicar_puerta("cerrando", p.nombre);
            do {
                r = mover_hasta(0, p.vel_cierre, TIEMPO_MAX_MOV_MS, true, &nuevo);
                // "modo normal" mientras cierra no cambia nada: seguir cerrando
            } while (r == MOV_INTERRUMPIDO && nuevo.tipo == ORDEN_NORMAL);

            if (r == MOV_INTERRUMPIDO) {
                // Llego otra tarjeta (o "mantener abierta") mientras cerraba
                p = (nuevo.tipo == ORDEN_MANTENER) ? nuevo
                                                   : perfil_combinar(p, nuevo);
                continue;
            }
            if (r == MOV_ATASCO &&
                posicion > CONFIG_MOTOR_PULSOS_APERTURA / 10) {
                // Se freno lejos del tope: hay alguien o algo en la puerta
                reaperturas++;
                publicar_puerta("obstruida", p.nombre);

                if (reaperturas >= MAX_REAPERTURAS) {
                    // Varias veces seguidas: no seguir abriendo y cerrando
                    // solo. Queda quieta hasta que pase otra tarjeta.
                    ESP_LOGE(TAG, "OBSTACULO %d veces seguidas: la puerta se "
                                  "queda quieta hasta la proxima tarjeta",
                             reaperturas);
                    publicar_puerta("detenida", p.nombre);
                    do {
                        xQueueReceive(cola_puerta, &nuevo, portMAX_DELAY);
                    } while (nuevo.tipo == ORDEN_NORMAL);
                    p = (nuevo.tipo == ORDEN_MANTENER) ? nuevo
                                                       : perfil_combinar(p, nuevo);
                    reaperturas = 0;
                    continue;
                }
                ESP_LOGW(TAG, "OBSTACULO al cerrar (%d/%d): la puerta vuelve "
                              "a abrir", reaperturas, MAX_REAPERTURAS);
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            // Llego a 0, o se freno muy cerca del tope (ya cerro)
            posicion = 0;
            break;
        }
        publicar_puerta("cerrada", p.nombre);
    }
}

static void motor_iniciar(void)
{
    // Pines de sentido
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << MOTOR_IN1) | (1ULL << MOTOR_IN2),
        .mode = GPIO_MODE_OUTPUT
    };
    CHECK(gpio_config(&io));
    gpio_set_level(MOTOR_IN1, 0);
    gpio_set_level(MOTOR_IN2, 0);

    // PWM de velocidad en ENA
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = PWM_FRECUENCIA_HZ,
        .clk_cfg = LEDC_AUTO_CLK
    };
    CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t canal = {
        .gpio_num = MOTOR_ENA,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0
    };
    CHECK(ledc_channel_config(&canal));

    // Encoder en cuadratura (cuenta los 4 flancos de A y B)
    pcnt_unit_config_t unidad = {
        .high_limit = 30000,
        .low_limit = -30000,
        .flags.accum_count = 1,      // sigue contando al pasar los limites
    };
    CHECK(pcnt_new_unit(&unidad, &encoder));

    pcnt_glitch_filter_config_t filtro = { .max_glitch_ns = 1000 };
    CHECK(pcnt_unit_set_glitch_filter(encoder, &filtro));

    pcnt_chan_config_t cfg_a = {
        .edge_gpio_num = ENCODER_A, .level_gpio_num = ENCODER_B
    };
    pcnt_chan_config_t cfg_b = {
        .edge_gpio_num = ENCODER_B, .level_gpio_num = ENCODER_A
    };
    pcnt_channel_handle_t canal_a, canal_b;
    CHECK(pcnt_new_channel(encoder, &cfg_a, &canal_a));
    CHECK(pcnt_new_channel(encoder, &cfg_b, &canal_b));

    CHECK(pcnt_channel_set_edge_action(canal_a,
        PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE));
    CHECK(pcnt_channel_set_level_action(canal_a,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));
    CHECK(pcnt_channel_set_edge_action(canal_b,
        PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE));
    CHECK(pcnt_channel_set_level_action(canal_b,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));

    CHECK(pcnt_unit_add_watch_point(encoder, 30000));
    CHECK(pcnt_unit_add_watch_point(encoder, -30000));

    // Pull-up por si el encoder es de colector abierto
    gpio_pullup_en(ENCODER_A);
    gpio_pullup_en(ENCODER_B);

    CHECK(pcnt_unit_enable(encoder));
    CHECK(pcnt_unit_clear_count(encoder));
    CHECK(pcnt_unit_start(encoder));

    cola_puerta = xQueueCreate(4, sizeof(perfil_puerta_t));
    xTaskCreate(tarea_puerta, "puerta", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "Motor listo (apertura = %d pulsos)",
             CONFIG_MOTOR_PULSOS_APERTURA);
}

// ===========================================================================
//  Logica de acceso
// ===========================================================================

static void procesar_tarjeta(const uint8_t *uid, uint8_t uid_len)
{
    // UID como texto: "B38C5391" (4 bytes) o "04A1B2C3D4E5F6" (7 bytes)
    char uid_texto[21];
    for (int i = 0; i < uid_len; i++) {
        snprintf(&uid_texto[i * 2], 3, "%02X", uid[i]);
    }

    ESP_LOGI(TAG, "Tarjeta detectada. UID (%d bytes): %s",
             uid_len, uid_texto);

    // UID de 4 bytes que empieza en 0x08 = UID ALEATORIO: lo usan los
    // celulares Android y muchas tarjetas bancarias. Cambia en cada
    // lectura, asi que no sirve para identificar a nadie.
    if (uid_len == 4 && uid[0] == 0x08) {
        ESP_LOGW(TAG, "Es un UID aleatorio (celular o tarjeta bancaria): "
                      "cambia en cada lectura");
    }

    // Sin conexion no podemos consultar al servidor: se niega el acceso
    if (!mqtt_conectado) {
        ESP_LOGW(TAG, "ACCESO DENEGADO - sin conexion con el servidor");
        indicar_denegado();
        return;
    }

    // Descartar respuestas viejas que hayan quedado en la cola
    xQueueReset(cola_respuestas);

    char json[64];
    snprintf(json, sizeof(json), "{\"uid\":\"%s\"}", uid_texto);

    if (esp_mqtt_client_publish(cliente_mqtt, TOPICO_LECTURA,
                                json, 0, 1, 0) < 0) {
        ESP_LOGW(TAG, "ACCESO DENEGADO - no se pudo enviar la lectura");
        indicar_denegado();
        return;
    }

    // Esperar la respuesta que corresponda a ESTA tarjeta
    respuesta_t r;
    while (xQueueReceive(cola_respuestas, &r,
                         pdMS_TO_TICKS(TIEMPO_ESPERA_MS)) == pdTRUE) {

        if (strcmp(r.uid, uid_texto) != 0) {
            continue;   // respuesta de otra lectura, se ignora
        }

        if (strcmp(r.resultado, "permitido") == 0) {
            perfil_puerta_t perfil = perfil_para_rol(r.rol);
            ESP_LOGI(TAG, "ACCESO PERMITIDO - %s (%s) -> puerta: perfil %s, "
                          "abierta %lu s, cierre al %d%% de PWM",
                     r.nombre, r.rol, perfil.nombre,
                     (unsigned long)(perfil.abierta_ms / 1000),
                     nivel_a_pwm(perfil.vel_cierre));
            xQueueSend(cola_puerta, &perfil, 0);
            indicar_permitido();
        } else {
            ESP_LOGW(TAG, "ACCESO DENEGADO - %s", r.motivo);
            indicar_denegado();
        }
        return;
    }

    ESP_LOGW(TAG, "ACCESO DENEGADO - el servidor no respondio a tiempo");
    indicar_denegado();
}

// ===========================================================================
//  Programa principal
// ===========================================================================

void app_main(void)
{
    ESP_LOGI(TAG, "SISTEMA DE CONTROL DE ACCESO - firmware %s",
             FIRMWARE_VERSION);

    // Lo primero: fijar los pines del puente H para que el motor no
    // de tirones mientras arranca el resto del sistema
    motor_iniciar();

    // NVS: memoria flash que el Wi-Fi necesita para guardar calibracion
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    CHECK(err);

    cola_respuestas = xQueueCreate(4, sizeof(respuesta_t));

    leds_iniciar();
    rfid_init();
    wifi_iniciar();

    // Esperar el Wi-Fi hasta 15 s; si no llega, seguimos igual
    // (el ESP32 sigue reintentando y mientras tanto niega los accesos)
    xEventGroupWaitBits(grupo_wifi, WIFI_CONECTADO_BIT,
                        pdFALSE, pdTRUE, pdMS_TO_TICKS(15000));

    mqtt_iniciar();

    ESP_LOGI(TAG, "Sistema preparado");
    ESP_LOGI(TAG, "Esperando credenciales...");

    uint8_t ultimo_uid[10] = {0};
    uint8_t ultimo_uid_len = 0;
    bool ultimo_uid_valido = false;

    // Ultima vez que se vio CUALQUIER tarjeta y la ultima tarjeta procesada
    TickType_t ultima_tarjeta_vista = xTaskGetTickCount();
    TickType_t ultima_vez_mismo_uid = 0;
    TickType_t ultimo_reinicio = xTaskGetTickCount();

    // La misma tarjeta solo cuenta otra vez si se retiro del lector
    // al menos este tiempo (si se deja apoyada, no repite el acceso)
    const TickType_t tiempo_retirada = pdMS_TO_TICKS(1500);

    // Cada cuanto se reinicia el RC522 cuando no hay tarjetas cerca
    const TickType_t periodo_reinicio = pdMS_TO_TICKS(5000);

    while (1) {

        TickType_t ahora = xTaskGetTickCount();

        if (rfid_request()) {

            uint8_t uid[10] = {0};
            uint8_t uid_len = 0;

            ultima_tarjeta_vista = ahora;

            if (rfid_read_uid(uid, &uid_len)) {

                bool misma_tarjeta =
                    ultimo_uid_valido &&
                    uid_len == ultimo_uid_len &&
                    memcmp(uid, ultimo_uid, uid_len) == 0 &&
                    (ahora - ultima_vez_mismo_uid) < tiempo_retirada;

                if (!misma_tarjeta) {
                    memcpy(ultimo_uid, uid, uid_len);
                    ultimo_uid_len = uid_len;
                    ultimo_uid_valido = true;
                    procesar_tarjeta(uid, uid_len);
                }

                // Se cuenta desde que se vio por ultima vez
                // (procesar_tarjeta tarda unos segundos)
                ultima_vez_mismo_uid = xTaskGetTickCount();
            }
        }
        // Sin tarjetas cerca durante un rato -> reiniciar el lector
        // para evitar que se quede "colgado"
        else if ((ahora - ultima_tarjeta_vista) > periodo_reinicio &&
                 (ahora - ultimo_reinicio) > periodo_reinicio) {

            rfid_reiniciar();
            ultimo_reinicio = xTaskGetTickCount();
        }

        vTaskDelay(pdMS_TO_TICKS(150));
    }
}
