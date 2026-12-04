/*
 * main.c - Control de acceso RFID (ESP32-S3 + RC522) con puerta motorizada.
 *
 * Flujo:
 *   1. Se conecta al Wi-Fi (maquina de estados propia) y al broker MQTT
 *      por TLS (mqtts://, puerto 8883) verificando el certificado.
 *   2. Cuando lee una tarjeta, publica el UID y espera la respuesta del
 *      servidor (permitido / denegado). Sin respuesta -> DENEGADO.
 *   3. Si el acceso es permitido, el motor (L298N + encoder) abre la puerta.
 *      El tiempo abierta y la velocidad de cierre dependen del rol.
 *      Si algo bloquea la puerta mientras cierra, vuelve a abrir.
 *   4. Cada lectura queda guardada en la flash (NVS, particion "registro")
 *      y se envia como telemetria cuando hay conexion.
 *   5. El ESP32 sirve su propia pagina web (http://<ip del ESP32>/).
 *
 * Reparto en los dos nucleos (FreeRTOS SMP):
 *   Nucleo 0 (PRO_CPU, red):    tarea_wifi, MQTT, servidor web, telemetria
 *   Nucleo 1 (APP_CPU, logica): tarea_rfid (lector), tarea_puerta (motor)
 *   Comunicacion entre tareas: colas, mutex, semaforo y event group.
 *
 * Configuracion (Wi-Fi, broker, motor): menuconfig -> "Control de acceso RFID".
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "led_strip.h"

#define FIRMWARE_VERSION "2.0.0"

// Topicos MQTT (deben coincidir con mqtt_cliente.py del servidor)
#define TOPICO_LECTURA    "hospital/acceso/lectura"
#define TOPICO_RESPUESTA  "hospital/acceso/respuesta"
#define TOPICO_ESTADO     "hospital/acceso/estado"
#define TOPICO_PUERTA     "hospital/acceso/puerta"      // abriendo, abierta, ...
#define TOPICO_COMANDO    "hospital/acceso/comando"     // ordenes del dashboard
#define TOPICO_TELEMETRIA "hospital/acceso/telemetria"  // salud del equipo
#define TOPICO_REGISTRO   "hospital/acceso/registro"    // copia del registro local

// Tiempo maximo esperando la respuesta del servidor
#define TIEMPO_ESPERA_MS 3000

// Reparto de tareas entre los dos nucleos
#define NUCLEO_RED     0     // PRO_CPU: Wi-Fi, MQTT, servidor web, telemetria
#define NUCLEO_LOGICA  1     // APP_CPU: lector RFID y motor de la puerta

// Archivos incrustados en el firmware (ver main/CMakeLists.txt)
extern const char ca_crt_inicio[]     asm("_binary_ca_crt_start");
extern const char index_html_inicio[] asm("_binary_index_html_start");

static const char *TAG = "CONTROL_ACCESO";

#define CHECK(x) ESP_ERROR_CHECK(x)

// ===========================================================================
//  Comunicacion entre tareas (IPC)
// ===========================================================================

// Event group de red: lo escriben las tareas del nucleo 0 y lo leen todas
static EventGroupHandle_t grupo_red;
#define WIFI_CONECTADO_BIT  BIT0
#define MQTT_CONECTADO_BIT  BIT1

static SemaphoreHandle_t mutex_puerta;    // protege estado_puerta
static SemaphoreHandle_t mutex_red;       // protege IP / estado del Wi-Fi
static SemaphoreHandle_t mutex_registro;  // protege los indices del registro
static SemaphoreHandle_t sem_rfid_irq;    // ISR del pin IRQ -> tarea_rfid

static QueueHandle_t cola_respuestas;     // MQTT -> tarea_rfid
static QueueHandle_t cola_puerta;         // tarea_rfid / MQTT / web -> tarea_puerta
static QueueHandle_t cola_wifi;           // eventos Wi-Fi -> tarea_wifi

static bool mqtt_esta_conectado(void)
{
    return (xEventGroupGetBits(grupo_red) & MQTT_CONECTADO_BIT) != 0;
}

static uint32_t segundos_encendido(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

// Hora real (por SNTP). Devuelve 0 si todavia no se sincronizo.
static uint32_t hora_actual(void)
{
    time_t ahora = time(NULL);
    return (ahora > 1700000000) ? (uint32_t)ahora : 0;
}

// ===========================================================================
//  RC522 - lector RFID por SPI
// ===========================================================================

#define RFID_MOSI GPIO_NUM_11
#define RFID_MISO GPIO_NUM_13
#define RFID_SCK  GPIO_NUM_12
#define RFID_CS   GPIO_NUM_10
#define RFID_RST  GPIO_NUM_9
#define RFID_IRQ  GPIO_NUM_8     // pin IRQ del RC522 (interrupcion)

// Registros del MFRC522
#define REG_COMMAND       0x01
#define REG_COM_IEN       0x02
#define REG_DIV_IEN       0x03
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

static spi_device_handle_t rfid;
static volatile uint32_t rfid_irq_contador = 0;   // cuantas veces salto la ISR

/*
 * ISR del pin IRQ del RC522. Esta en IRAM (IRAM_ATTR) para que funcione
 * aunque la cache de la flash este ocupada, y hace lo minimo: solo
 * despierta a tarea_rfid con un semaforo. Todo el trabajo (leer
 * registros por SPI) se hace despues en la tarea, no aqui.
 */
static void IRAM_ATTR rfid_isr(void *arg)
{
    BaseType_t despertar = pdFALSE;
    rfid_irq_contador++;
    xSemaphoreGiveFromISR(sem_rfid_irq, &despertar);
    portYIELD_FROM_ISR(despertar);
}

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

    // Configuracion recomendada del temporizador (~25 ms de espera)
    CHECK(reg_write(REG_T_MODE, 0x80));
    CHECK(reg_write(REG_T_PRESCALER, 0xA9));
    CHECK(reg_write(REG_T_RELOAD_H, 0x03));
    CHECK(reg_write(REG_T_RELOAD_L, 0xE8));

    CHECK(reg_write(REG_TX_ASK, 0x40));
    CHECK(reg_write(REG_MODE, 0x3D));

    uint8_t tx_ctrl = 0;
    CHECK(reg_read(REG_TX_CONTROL, &tx_ctrl));
    CHECK(reg_write(REG_TX_CONTROL, tx_ctrl | 0x03));

    // Pin IRQ: salida push-pull, activo en BAJO. Avisa cuando llega una
    // respuesta (RxIRq), al terminar (IdleIRq), por error (ErrIRq) o
    // cuando se acaba el tiempo sin tarjeta (TimerIRq).
    CHECK(reg_write(REG_DIV_IEN, 0x80));
    CHECK(reg_write(REG_COM_IEN, 0x80 | 0x20 | 0x10 | 0x02 | 0x01));

    uint8_t version = 0;
    CHECK(reg_read(REG_VERSION, &version));
    return version;
}

// Inicializar lector, antena e interrupcion.
// Se llama desde tarea_rfid, asi la interrupcion queda en el nucleo 1.
static void rfid_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << RFID_RST,
        .mode = GPIO_MODE_OUTPUT
    };
    CHECK(gpio_config(&io));

    // Pin IRQ: entrada con pull-up, interrupcion en flanco de bajada
    gpio_config_t irq = {
        .pin_bit_mask = 1ULL << RFID_IRQ,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE
    };
    CHECK(gpio_config(&irq));

    esp_err_t err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   // ya instalado = ok
        CHECK(err);
    }
    CHECK(gpio_isr_handler_add(RFID_IRQ, rfid_isr, NULL));

    rfid_reset_hw();
    spi_init_rfid();

    uint8_t version = rfid_configurar();

    ESP_LOGI(TAG, "RC522 VersionReg: 0x%02X", version);
    ESP_LOGI(TAG, "Antena RFID activada (IRQ en GPIO %d, nucleo %d)",
             RFID_IRQ, xPortGetCoreID());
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
    CHECK(reg_write(REG_COM_IRQ, 0x7F));      // borrar avisos (IRQ vuelve a alto)
    CHECK(reg_write(REG_FIFO_LEVEL, 0x80));

    for (int i = 0; i < send_len; i++) {
        CHECK(reg_write(REG_FIFO_DATA, send[i]));
    }

    // Descartar un aviso viejo de la ISR antes de empezar
    xSemaphoreTake(sem_rfid_irq, 0);

    CHECK(reg_write(REG_BIT_FRAMING, last_bits & 0x07));
    CHECK(reg_write(REG_COMMAND, CMD_TRANSCEIVE));
    CHECK(reg_write(REG_BIT_FRAMING,
                    0x80 | (last_bits & 0x07)));

    // Dormir hasta que la ISR avise (respuesta, error o tiempo agotado).
    // Mientras tanto el nucleo 1 queda libre para la tarea de la puerta.
    // Si el pin IRQ no esta conectado, se despierta a los 40 ms y
    // se revisa igual por SPI (sigue funcionando, solo mas lento).
    xSemaphoreTake(sem_rfid_irq, pdMS_TO_TICKS(40));

    bool finished = false;

    // Confirmar por registro que termino (hasta ~30 ms mas)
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
//  Registro local de accesos (NVS en la particion "registro" de la flash)
// ===========================================================================
//
// NVS reparte las escrituras por toda la particion (nivelacion de desgaste)
// y cada escritura es atomica: si se va la luz a mitad, queda el dato
// anterior completo, nunca uno a medias (resistente a cortes de energia).
//
// Es un buffer circular de REGISTRO_MAX lecturas: claves "r00".."r63".
// "sig" = numero de la proxima lectura, "env" = primera aun no enviada.

#define REGISTRO_PARTICION "registro"
#define REGISTRO_MAX       64

typedef struct {
    uint32_t seq;            // numero de lectura (sube siempre)
    uint32_t fecha;          // hora real (epoch) o 0 si no habia hora
    uint32_t encendido_s;    // segundos desde que arranco el ESP32
    char     uid[21];
    char     resultado[12];  // "permitido" / "denegado"
    char     nombre[40];
    char     detalle[48];    // rol si se permitio, motivo si se nego
} registro_t;

static nvs_handle_t nvs_registro;
static bool registro_listo = false;
static uint32_t reg_siguiente = 0;    // protegidos por mutex_registro
static uint32_t reg_enviado = 0;

static void registro_iniciar(void)
{
    esp_err_t err = nvs_flash_init_partition(REGISTRO_PARTICION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition(REGISTRO_PARTICION);
        err = nvs_flash_init_partition(REGISTRO_PARTICION);
    }
    if (err == ESP_OK) {
        err = nvs_open_from_partition(REGISTRO_PARTICION, "accesos",
                                      NVS_READWRITE, &nvs_registro);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No se pudo abrir el registro en flash (%s). "
                      "Revisar la tabla de particiones.", esp_err_to_name(err));
        return;
    }
    nvs_get_u32(nvs_registro, "sig", &reg_siguiente);
    nvs_get_u32(nvs_registro, "env", &reg_enviado);
    registro_listo = true;
    ESP_LOGI(TAG, "Registro en flash: %lu lecturas guardadas, %lu sin enviar",
             (unsigned long)(reg_siguiente < REGISTRO_MAX ? reg_siguiente : REGISTRO_MAX),
             (unsigned long)(reg_siguiente - reg_enviado));
}

static void registro_clave(uint32_t seq, char clave[8])
{
    snprintf(clave, 8, "r%02lu", (unsigned long)(seq % REGISTRO_MAX));
}

static void registro_agregar(const char *uid, const char *resultado,
                             const char *nombre, const char *detalle)
{
    if (!registro_listo) {
        return;
    }
    registro_t r = {0};
    r.fecha = hora_actual();
    r.encendido_s = segundos_encendido();
    strlcpy(r.uid, uid, sizeof(r.uid));
    strlcpy(r.resultado, resultado, sizeof(r.resultado));
    strlcpy(r.nombre, nombre ? nombre : "", sizeof(r.nombre));
    strlcpy(r.detalle, detalle ? detalle : "", sizeof(r.detalle));

    xSemaphoreTake(mutex_registro, portMAX_DELAY);
    r.seq = reg_siguiente;
    char clave[8];
    registro_clave(r.seq, clave);
    nvs_set_blob(nvs_registro, clave, &r, sizeof(r));
    reg_siguiente++;
    if (reg_siguiente - reg_enviado > REGISTRO_MAX) {
        reg_enviado = reg_siguiente - REGISTRO_MAX;   // se sobrescribio el mas viejo
    }
    nvs_set_u32(nvs_registro, "sig", reg_siguiente);
    nvs_set_u32(nvs_registro, "env", reg_enviado);
    esp_err_t err = nvs_commit(nvs_registro);
    xSemaphoreGive(mutex_registro);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No se pudo guardar la lectura en flash: %s",
                 esp_err_to_name(err));
    }
}

static bool registro_leer(uint32_t seq, registro_t *r)
{
    bool ok = false;
    xSemaphoreTake(mutex_registro, portMAX_DELAY);
    if (registro_listo && seq < reg_siguiente &&
        reg_siguiente - seq <= REGISTRO_MAX) {
        char clave[8];
        size_t tam = sizeof(*r);
        registro_clave(seq, clave);
        ok = nvs_get_blob(nvs_registro, clave, r, &tam) == ESP_OK &&
             tam == sizeof(*r) && r->seq == seq;
    }
    xSemaphoreGive(mutex_registro);
    return ok;
}

static void registro_contadores(uint32_t *total, uint32_t *pendientes)
{
    xSemaphoreTake(mutex_registro, portMAX_DELAY);
    *total = reg_siguiente;
    *pendientes = reg_siguiente - reg_enviado;
    xSemaphoreGive(mutex_registro);
}

// Primera lectura aun no enviada a la telemetria (false si no hay)
static bool registro_pendiente(registro_t *r)
{
    uint32_t seq;
    xSemaphoreTake(mutex_registro, portMAX_DELAY);
    bool hay = registro_listo && reg_enviado < reg_siguiente;
    seq = reg_enviado;
    xSemaphoreGive(mutex_registro);

    if (hay && !registro_leer(seq, r)) {
        // Entrada ilegible: saltarla para no quedar atascados
        xSemaphoreTake(mutex_registro, portMAX_DELAY);
        if (reg_enviado == seq) {
            reg_enviado++;
        }
        xSemaphoreGive(mutex_registro);
        return false;
    }
    return hay;
}

static void registro_marcar_enviado(uint32_t seq)
{
    xSemaphoreTake(mutex_registro, portMAX_DELAY);
    if (reg_enviado == seq) {
        reg_enviado++;
        nvs_set_u32(nvs_registro, "env", reg_enviado);
        nvs_commit(nvs_registro);
    }
    xSemaphoreGive(mutex_registro);
}

// Convierte una lectura del registro a JSON (para la web y la telemetria)
static cJSON *registro_a_json(const registro_t *r)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "seq", r->seq);
    if (r->fecha != 0) {
        char texto[24];
        time_t t = r->fecha;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(texto, sizeof(texto), "%Y-%m-%d %H:%M:%S", &tm);
        cJSON_AddStringToObject(o, "fecha", texto);
    } else {
        cJSON_AddStringToObject(o, "fecha", "");
    }
    cJSON_AddNumberToObject(o, "encendido_s", r->encendido_s);
    cJSON_AddStringToObject(o, "uid", r->uid);
    cJSON_AddStringToObject(o, "resultado", r->resultado);
    cJSON_AddStringToObject(o, "nombre", r->nombre);
    cJSON_AddStringToObject(o, "detalle", r->detalle);
    return o;
}

// ===========================================================================
//  Wi-Fi: maquina de estados asincrona (eventos de esp_netif)
// ===========================================================================
//
//   INICIANDO --(STA_START)--> CONECTANDO --(GOT_IP)--> CONECTADO
//                                  |                        |
//                            (DISCONNECTED)           (DISCONNECTED)
//                                  v                        |
//                              ESPERANDO <------------------+
//                                  |  espera 1, 2, 4 ... 30 s
//                                  +--(se cumple)--> CONECTANDO
//
// El manejador de eventos solo mete el evento en una cola; la decision la
// toma tarea_wifi (nucleo 0). Asi el manejador nunca se bloquea.

typedef enum {
    WIFI_INICIANDO,
    WIFI_CONECTANDO,
    WIFI_CONECTADO,
    WIFI_ESPERANDO,
} estado_wifi_t;

static const char *NOMBRE_ESTADO_WIFI[] = {
    "iniciando", "conectando", "conectado", "esperando"
};

typedef enum {
    EV_WIFI_INICIADO,
    EV_WIFI_DESCONECTADO,
    EV_WIFI_IP,
    EV_WIFI_IP_PERDIDA,
} tipo_evento_wifi_t;

typedef struct {
    tipo_evento_wifi_t tipo;
    int  razon;               // motivo de la desconexion
    char ip[16];
} evento_wifi_t;

// Protegidos por mutex_red
static estado_wifi_t estado_wifi = WIFI_INICIANDO;
static char ip_texto[16] = "0.0.0.0";
static uint32_t wifi_reintentos = 0;

static void red_leer(estado_wifi_t *estado, char ip[16], uint32_t *reintentos)
{
    xSemaphoreTake(mutex_red, portMAX_DELAY);
    if (estado) *estado = estado_wifi;
    if (ip) strlcpy(ip, ip_texto, 16);
    if (reintentos) *reintentos = wifi_reintentos;
    xSemaphoreGive(mutex_red);
}

static void wifi_cambiar_estado(estado_wifi_t nuevo)
{
    xSemaphoreTake(mutex_red, portMAX_DELAY);
    estado_wifi_t viejo = estado_wifi;
    estado_wifi = nuevo;
    xSemaphoreGive(mutex_red);
    if (viejo != nuevo) {
        ESP_LOGI(TAG, "Wi-Fi: %s -> %s", NOMBRE_ESTADO_WIFI[viejo],
                 NOMBRE_ESTADO_WIFI[nuevo]);
    }
}

static int wifi_rssi(void)
{
    wifi_ap_record_t ap;
    return (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
}

// Solo traduce el evento y lo encola (corre en la tarea de eventos)
static void manejador_wifi(void *arg, esp_event_base_t base,
                           int32_t id, void *datos)
{
    evento_wifi_t ev = {0};

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ev.tipo = EV_WIFI_INICIADO;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ev.tipo = EV_WIFI_DESCONECTADO;
        ev.razon = ((wifi_event_sta_disconnected_t *)datos)->reason;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ev.tipo = EV_WIFI_IP;
        snprintf(ev.ip, sizeof(ev.ip), IPSTR,
                 IP2STR(&((ip_event_got_ip_t *)datos)->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        ev.tipo = EV_WIFI_IP_PERDIDA;
    } else {
        return;
    }
    xQueueSend(cola_wifi, &ev, 0);
}

static void mqtt_iniciar(void);
static void servidor_web_iniciar(void);

static void tarea_wifi(void *arg)
{
    ESP_LOGI(TAG, "tarea_wifi en nucleo %d", xPortGetCoreID());

    const uint32_t ESPERA_MIN_MS = 1000;
    const uint32_t ESPERA_MAX_MS = 30000;
    uint32_t espera_ms = ESPERA_MIN_MS;
    TickType_t reintentar_en = 0;
    bool servicios_iniciados = false;
    evento_wifi_t ev;

    while (1) {
        estado_wifi_t estado;
        red_leer(&estado, NULL, NULL);

        TickType_t limite = portMAX_DELAY;
        if (estado == WIFI_ESPERANDO) {
            int32_t falta = (int32_t)(reintentar_en - xTaskGetTickCount());
            limite = (falta > 0) ? (TickType_t)falta : 0;
        }

        if (xQueueReceive(cola_wifi, &ev, limite) != pdTRUE) {
            // Se cumplio la espera: reintentar
            wifi_cambiar_estado(WIFI_CONECTANDO);
            esp_wifi_connect();
            continue;
        }

        switch (ev.tipo) {

        case EV_WIFI_INICIADO:
            ESP_LOGI(TAG, "Conectando al Wi-Fi \"%s\"...", CONFIG_WIFI_SSID);
            wifi_cambiar_estado(WIFI_CONECTANDO);
            esp_wifi_connect();
            break;

        case EV_WIFI_DESCONECTADO: {
            xEventGroupClearBits(grupo_red, WIFI_CONECTADO_BIT);
            xSemaphoreTake(mutex_red, portMAX_DELAY);
            wifi_reintentos++;
            uint32_t n = wifi_reintentos;
            xSemaphoreGive(mutex_red);

            ESP_LOGW(TAG, "Wi-Fi desconectado (motivo %d). Reintento %lu en %lu s",
                     ev.razon, (unsigned long)n, (unsigned long)(espera_ms / 1000));
            reintentar_en = xTaskGetTickCount() + pdMS_TO_TICKS(espera_ms);
            espera_ms = (espera_ms * 2 > ESPERA_MAX_MS) ? ESPERA_MAX_MS
                                                         : espera_ms * 2;
            wifi_cambiar_estado(WIFI_ESPERANDO);
            break;
        }

        case EV_WIFI_IP:
            xSemaphoreTake(mutex_red, portMAX_DELAY);
            strlcpy(ip_texto, ev.ip, sizeof(ip_texto));
            wifi_reintentos = 0;
            xSemaphoreGive(mutex_red);
            espera_ms = ESPERA_MIN_MS;
            wifi_cambiar_estado(WIFI_CONECTADO);
            xEventGroupSetBits(grupo_red, WIFI_CONECTADO_BIT);
            ESP_LOGI(TAG, "Wi-Fi conectado. IP del ESP32: %s  ->  pagina: http://%s/",
                     ev.ip, ev.ip);

            if (!servicios_iniciados) {
                // Una sola vez: despues se reconectan solos
                esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                esp_netif_sntp_init(&sntp);
                mqtt_iniciar();
                servidor_web_iniciar();
                servicios_iniciados = true;
            }
            break;

        case EV_WIFI_IP_PERDIDA:
            xEventGroupClearBits(grupo_red, WIFI_CONECTADO_BIT);
            ESP_LOGW(TAG, "Se perdio la IP");
            break;
        }
    }
}

static void wifi_iniciar(void)
{
    CHECK(esp_netif_init());
    CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    CHECK(esp_wifi_init(&cfg));

    CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, manejador_wifi, NULL, NULL));
    CHECK(esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, manejador_wifi, NULL, NULL));

    wifi_config_t wifi_cfg = {0};
    strlcpy((char *)wifi_cfg.sta.ssid, CONFIG_WIFI_SSID,
            sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, CONFIG_WIFI_PASSWORD,
            sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    xTaskCreatePinnedToCore(tarea_wifi, "wifi_fsm", 4096, NULL, 5, NULL,
                            NUCLEO_RED);
    CHECK(esp_wifi_start());     // genera STA_START -> la maquina arranca
}

// ===========================================================================
//  MQTT sobre TLS
// ===========================================================================

static esp_mqtt_client_handle_t cliente_mqtt;

// Respuesta del servidor ya separada en campos
typedef struct {
    char uid[21];
    char resultado[16];
    char nombre[64];
    char rol[48];
    char motivo[64];
} respuesta_t;

// Ordenes para la puerta (definida en la parte del motor)
static void puerta_orden(const char *accion, const char *origen);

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
    char ip[16];
    red_leer(NULL, ip, NULL);

    char json[200];
    snprintf(json, sizeof(json),
             "{\"estado\":\"en_linea\",\"dispositivo\":\"%s\","
             "\"ip\":\"%s\",\"firmware\":\"%s\",\"rssi\":%d}",
             CONFIG_DISPOSITIVO_NOMBRE, ip, FIRMWARE_VERSION, wifi_rssi());

    esp_mqtt_client_publish(cliente_mqtt, TOPICO_ESTADO, json, 0, 1, 1);
}

static bool topico_es(esp_mqtt_event_handle_t evento, const char *topico)
{
    return evento->topic_len == (int)strlen(topico) &&
           strncmp(evento->topic, topico, evento->topic_len) == 0;
}

// Esta funcion la llama el cliente MQTT (nucleo 0) cuando pasa algo
static void manejador_mqtt(void *arg, esp_event_base_t base,
                           int32_t id, void *datos)
{
    esp_mqtt_event_handle_t evento = (esp_mqtt_event_handle_t)datos;

    switch ((esp_mqtt_event_id_t)id) {

    case MQTT_EVENT_CONNECTED:
        xEventGroupSetBits(grupo_red, MQTT_CONECTADO_BIT);
        ESP_LOGI(TAG, "Conectado al broker MQTT por TLS (certificado verificado)");
        esp_mqtt_client_subscribe(cliente_mqtt, TOPICO_RESPUESTA, 1);
        esp_mqtt_client_subscribe(cliente_mqtt, TOPICO_COMANDO, 1);
        publicar_estado_en_linea();
        break;

    case MQTT_EVENT_DISCONNECTED:
        xEventGroupClearBits(grupo_red, MQTT_CONECTADO_BIT);
        ESP_LOGW(TAG, "Desconectado del broker MQTT (reintentando...)");
        break;

    case MQTT_EVENT_ERROR:
        if (evento->error_handle &&
            evento->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            ESP_LOGW(TAG, "Error de conexion TLS (esp-tls 0x%x, mbedtls -0x%x). "
                          "Revisa la IP del broker, el puerto 8883 y el certificado.",
                     evento->error_handle->esp_tls_last_esp_err,
                     -evento->error_handle->esp_tls_stack_err);
        }
        break;

    case MQTT_EVENT_DATA: {
        // Copiar el mensaje a un texto terminado en '\0'
        char texto[256];
        int n = evento->data_len;
        if (n > (int)sizeof(texto) - 1) {
            n = sizeof(texto) - 1;
        }
        memcpy(texto, evento->data, n);
        texto[n] = '\0';

        // Orden del dashboard para la puerta: {"accion": "mantener_abierta"}
        if (topico_es(evento, TOPICO_COMANDO)) {
            char accion[32];
            if (json_texto(texto, "accion", accion, sizeof(accion))) {
                puerta_orden(accion, "dashboard");
            }
            break;
        }

        if (!topico_es(evento, TOPICO_RESPUESTA)) {
            break;
        }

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
        // TLS: el ESP32 solo acepta al broker si su certificado esta
        // firmado por NUESTRA autoridad (ca.crt) y su nombre coincide.
        .broker.verification.certificate = ca_crt_inicio,
        .broker.verification.common_name = CONFIG_MQTT_TLS_NOMBRE,
        .credentials.client_id = CONFIG_DISPOSITIVO_NOMBRE,
        .session.keepalive = 15,
        .session.last_will = {
            .topic = TOPICO_ESTADO,
            .msg = ultima_voluntad,
            .qos = 1,
            .retain = 1,
        },
    };

    if (strncmp(CONFIG_MQTT_BROKER_URI, "mqtts://", 8) != 0) {
        ESP_LOGW(TAG, "OJO: el broker no usa TLS (%s). Deberia ser mqtts://...:8883",
                 CONFIG_MQTT_BROKER_URI);
    }

    cliente_mqtt = esp_mqtt_client_init(&cfg);
    CHECK(esp_mqtt_client_register_event(
        cliente_mqtt, ESP_EVENT_ANY_ID, manejador_mqtt, NULL));
    CHECK(esp_mqtt_client_start(cliente_mqtt));

    ESP_LOGI(TAG, "Conectando al broker %s (TLS, nombre esperado \"%s\")...",
             CONFIG_MQTT_BROKER_URI, CONFIG_MQTT_TLS_NOMBRE);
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

/*
 * Estado de la puerta COMPARTIDO entre nucleos: lo escribe tarea_puerta
 * (nucleo 1) y lo leen el servidor web, MQTT y la telemetria (nucleo 0).
 * Siempre se accede con mutex_puerta tomado.
 */
typedef struct {
    char     estado[12];     // cerrada, abriendo, abierta, cerrando, ...
    char     perfil[24];
    int      posicion;
    bool     fija;           // "mantener abierta" desde el dashboard
    uint32_t aperturas;      // contadores que se guardan en flash (NVS)
    uint32_t obstaculos;
} estado_puerta_t;

static estado_puerta_t estado_puerta = { "iniciando", "-", 0, false, 0, 0 };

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
static int posicion = 0;                // pulsos desde "cerrada" (solo tarea_puerta)

static void puerta_leer(estado_puerta_t *copia)
{
    xSemaphoreTake(mutex_puerta, portMAX_DELAY);
    *copia = estado_puerta;
    xSemaphoreGive(mutex_puerta);
}

static bool puerta_es_fija(void)
{
    xSemaphoreTake(mutex_puerta, portMAX_DELAY);
    bool fija = estado_puerta.fija;
    xSemaphoreGive(mutex_puerta);
    return fija;
}

// Configuracion persistente de la puerta (NVS, particion "nvs", espacio "puerta")
static void config_guardar(void)
{
    estado_puerta_t p;
    puerta_leer(&p);

    nvs_handle_t h;
    if (nvs_open("puerta", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "fija", p.fija ? 1 : 0);
    nvs_set_u32(h, "aperturas", p.aperturas);
    nvs_set_u32(h, "obstaculos", p.obstaculos);
    nvs_commit(h);
    nvs_close(h);
}

static void config_cargar(void)
{
    nvs_handle_t h;
    uint8_t fija = 0;
    uint32_t aperturas = 0, obstaculos = 0;

    if (nvs_open("puerta", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "fija", &fija);
        nvs_get_u32(h, "aperturas", &aperturas);
        nvs_get_u32(h, "obstaculos", &obstaculos);
        nvs_close(h);
    }
    xSemaphoreTake(mutex_puerta, portMAX_DELAY);
    estado_puerta.fija = fija;
    estado_puerta.aperturas = aperturas;
    estado_puerta.obstaculos = obstaculos;
    xSemaphoreGive(mutex_puerta);

    ESP_LOGI(TAG, "Config en flash: %lu aperturas, %lu obstaculos, modo fijo %s",
             (unsigned long)aperturas, (unsigned long)obstaculos,
             fija ? "SI" : "no");
}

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

// Actualiza el estado compartido (con mutex) y lo publica por MQTT
static void publicar_puerta(const char *estado, const char *perfil)
{
    bool contador_cambio = false;
    estado_puerta_t p;

    xSemaphoreTake(mutex_puerta, portMAX_DELAY);
    strlcpy(estado_puerta.estado, estado, sizeof(estado_puerta.estado));
    strlcpy(estado_puerta.perfil, perfil, sizeof(estado_puerta.perfil));
    estado_puerta.posicion = posicion;
    if (strcmp(estado, "abriendo") == 0) {
        estado_puerta.aperturas++;
        contador_cambio = true;
    } else if (strcmp(estado, "obstruida") == 0) {
        estado_puerta.obstaculos++;
        contador_cambio = true;
    }
    p = estado_puerta;
    xSemaphoreGive(mutex_puerta);

    ESP_LOGI(TAG, "Puerta: %s (perfil %s, posicion %d)",
             estado, perfil, posicion);

    if (contador_cambio) {
        config_guardar();
    }
    if (!mqtt_esta_conectado()) {
        return;
    }
    char json[192];
    snprintf(json, sizeof(json),
             "{\"estado\":\"%s\",\"perfil\":\"%s\",\"posicion\":%d,"
             "\"fija\":%s,\"dispositivo\":\"%s\"}",
             p.estado, p.perfil, p.posicion,
             p.fija ? "true" : "false",
             CONFIG_DISPOSITIVO_NOMBRE);
    esp_mqtt_client_publish(cliente_mqtt, TOPICO_PUERTA, json, 0, 0, 1);
}

// "mantener_abierta" o "modo_normal". Llega desde MQTT o desde la web local
// (las dos en el nucleo 0); se pasa a tarea_puerta (nucleo 1) por la cola.
static void puerta_orden(const char *accion, const char *origen)
{
    perfil_puerta_t orden;
    bool fija;

    if (strcmp(accion, "mantener_abierta") == 0) {
        fija = true;
        orden = (perfil_puerta_t){"manual", 0, NIVEL_NORMAL, ORDEN_MANTENER};
    } else if (strcmp(accion, "modo_normal") == 0) {
        fija = false;
        // Al volver a modo normal cierra 1,5 s despues
        orden = (perfil_puerta_t){"manual", 1500, NIVEL_NORMAL, ORDEN_NORMAL};
    } else {
        ESP_LOGW(TAG, "Orden desconocida (%s): %s", origen, accion);
        return;
    }

    xSemaphoreTake(mutex_puerta, portMAX_DELAY);
    estado_puerta.fija = fija;
    xSemaphoreGive(mutex_puerta);
    config_guardar();      // sobrevive a un reinicio o corte de luz

    ESP_LOGW(TAG, "Orden (%s): %s", origen, accion);
    xQueueSend(cola_puerta, &orden, 0);
}

/*
 * Mueve la puerta hasta 'objetivo' (en pulsos) con arranque suave.
 * Se detiene si llega, si se atasca, si se pasa del tiempo o (si es
 * interrumpible) si llega otra tarjeta; en ese caso deja el perfil
 * nuevo en *nuevo.
 *
 * Se usa el valor absoluto de los pulsos y el sentido de la orden, asi
 * que no importa si los cables amarillo y blanco estan al reves.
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
    ESP_LOGI(TAG, "tarea_puerta en nucleo %d", xPortGetCoreID());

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

    // Si antes del reinicio estaba "mantener abierta", se respeta
    if (puerta_es_fija()) {
        ESP_LOGW(TAG, "La puerta estaba en modo FIJO antes del reinicio: se abre");
        perfil_puerta_t orden = {"manual", 0, NIVEL_NORMAL, ORDEN_MANTENER};
        xQueueSend(cola_puerta, &orden, 0);
    }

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
                TickType_t espera = puerta_es_fija()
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

// Lo primero al arrancar: pines del puente H en reposo (motor quieto)
static void motor_pines_seguros(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << MOTOR_IN1) | (1ULL << MOTOR_IN2) |
                        (1ULL << MOTOR_ENA),
        .mode = GPIO_MODE_OUTPUT
    };
    gpio_config(&io);
    gpio_set_level(MOTOR_IN1, 0);
    gpio_set_level(MOTOR_IN2, 0);
    gpio_set_level(MOTOR_ENA, 0);
}

static void motor_iniciar(void)
{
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
    xTaskCreatePinnedToCore(tarea_puerta, "puerta", 4096, NULL, 5, NULL,
                            NUCLEO_LOGICA);

    ESP_LOGI(TAG, "Motor listo (apertura = %d pulsos)",
             CONFIG_MOTOR_PULSOS_APERTURA);
}

// ===========================================================================
//  Servidor web local (en el ESP32, nucleo 0)
// ===========================================================================
//
//   GET  /                 pagina (main/web/index.html, incrustada)
//   GET  /api/estado       JSON: puerta, Wi-Fi, MQTT, memoria, registro
//   GET  /api/registros    JSON: ultimas lecturas guardadas en la flash
//   POST /api/puerta?accion=mantener_abierta | modo_normal

static esp_err_t enviar_json(httpd_req_t *req, cJSON *raiz)
{
    char *texto = cJSON_PrintUnformatted(raiz);
    cJSON_Delete(raiz);
    if (texto == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, texto);
    free(texto);
    return err;
}

static esp_err_t web_inicio(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, index_html_inicio);
}

static esp_err_t web_estado(httpd_req_t *req)
{
    estado_puerta_t p;
    estado_wifi_t ew;
    char ip[16];
    uint32_t reintentos, total, pendientes;

    puerta_leer(&p);
    red_leer(&ew, ip, &reintentos);
    registro_contadores(&total, &pendientes);

    cJSON *raiz = cJSON_CreateObject();
    cJSON_AddStringToObject(raiz, "dispositivo", CONFIG_DISPOSITIVO_NOMBRE);
    cJSON_AddStringToObject(raiz, "firmware", FIRMWARE_VERSION);
    cJSON_AddNumberToObject(raiz, "encendido_s", segundos_encendido());
    cJSON_AddNumberToObject(raiz, "memoria_libre", esp_get_free_heap_size());
    cJSON_AddNumberToObject(raiz, "memoria_minima", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(raiz, "rfid_interrupciones", rfid_irq_contador);
    cJSON_AddBoolToObject(raiz, "hora_sincronizada", hora_actual() != 0);

    cJSON *puerta = cJSON_AddObjectToObject(raiz, "puerta");
    cJSON_AddStringToObject(puerta, "estado", p.estado);
    cJSON_AddStringToObject(puerta, "perfil", p.perfil);
    cJSON_AddNumberToObject(puerta, "posicion", p.posicion);
    cJSON_AddBoolToObject(puerta, "fija", p.fija);
    cJSON_AddNumberToObject(puerta, "aperturas", p.aperturas);
    cJSON_AddNumberToObject(puerta, "obstaculos", p.obstaculos);

    cJSON *wifi = cJSON_AddObjectToObject(raiz, "wifi");
    cJSON_AddStringToObject(wifi, "estado", NOMBRE_ESTADO_WIFI[ew]);
    cJSON_AddStringToObject(wifi, "ip", ip);
    cJSON_AddNumberToObject(wifi, "rssi", wifi_rssi());
    cJSON_AddNumberToObject(wifi, "reintentos", reintentos);

    cJSON *mqtt = cJSON_AddObjectToObject(raiz, "mqtt");
    cJSON_AddBoolToObject(mqtt, "conectado", mqtt_esta_conectado());
    cJSON_AddStringToObject(mqtt, "broker", CONFIG_MQTT_BROKER_URI);
    cJSON_AddBoolToObject(mqtt, "tls", strncmp(CONFIG_MQTT_BROKER_URI, "mqtts://", 8) == 0);

    cJSON *reg = cJSON_AddObjectToObject(raiz, "registro");
    cJSON_AddNumberToObject(reg, "total", total);
    cJSON_AddNumberToObject(reg, "pendientes", pendientes);

    return enviar_json(req, raiz);
}

static esp_err_t web_registros(httpd_req_t *req)
{
    uint32_t total, pendientes;
    registro_contadores(&total, &pendientes);

    cJSON *lista = cJSON_CreateArray();
    for (uint32_t i = 0; i < 20 && i < total && i < REGISTRO_MAX; i++) {
        registro_t r;
        if (registro_leer(total - 1 - i, &r)) {
            cJSON_AddItemToArray(lista, registro_a_json(&r));
        }
    }
    return enviar_json(req, lista);
}

static esp_err_t web_puerta(httpd_req_t *req)
{
    char consulta[64] = "";
    char accion[32] = "";

    httpd_req_get_url_query_str(req, consulta, sizeof(consulta));
    httpd_query_key_value(consulta, "accion", accion, sizeof(accion));

    if (strcmp(accion, "mantener_abierta") != 0 &&
        strcmp(accion, "modo_normal") != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "accion invalida");
        return ESP_FAIL;
    }
    puerta_orden(accion, "web local");

    cJSON *raiz = cJSON_CreateObject();
    cJSON_AddBoolToObject(raiz, "ok", true);
    cJSON_AddStringToObject(raiz, "accion", accion);
    return enviar_json(req, raiz);
}

static void servidor_web_iniciar(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.core_id = NUCLEO_RED;          // el servidor corre en el nucleo 0
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    httpd_handle_t servidor = NULL;
    if (httpd_start(&servidor, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "No se pudo iniciar el servidor web");
        return;
    }

    const httpd_uri_t rutas[] = {
        { .uri = "/",              .method = HTTP_GET,  .handler = web_inicio },
        { .uri = "/api/estado",    .method = HTTP_GET,  .handler = web_estado },
        { .uri = "/api/registros", .method = HTTP_GET,  .handler = web_registros },
        { .uri = "/api/puerta",    .method = HTTP_POST, .handler = web_puerta },
    };
    for (size_t i = 0; i < sizeof(rutas) / sizeof(rutas[0]); i++) {
        httpd_register_uri_handler(servidor, &rutas[i]);
    }
    ESP_LOGI(TAG, "Servidor web listo (puerto 80, nucleo %d)", NUCLEO_RED);
}

// ===========================================================================
//  Telemetria cifrada (por el mismo MQTT con TLS, nucleo 0)
// ===========================================================================
//
// Cada 5 s envia las lecturas del registro que aun no se mandaron
// (asi no se pierden si se cayo la red), y cada 30 s la salud del equipo.

static void publicar_telemetria(void)
{
    estado_puerta_t p;
    estado_wifi_t ew;
    uint32_t reintentos, total, pendientes;

    puerta_leer(&p);
    red_leer(&ew, NULL, &reintentos);
    registro_contadores(&total, &pendientes);

    cJSON *raiz = cJSON_CreateObject();
    cJSON_AddStringToObject(raiz, "dispositivo", CONFIG_DISPOSITIVO_NOMBRE);
    cJSON_AddStringToObject(raiz, "firmware", FIRMWARE_VERSION);
    cJSON_AddNumberToObject(raiz, "fecha", hora_actual());
    cJSON_AddNumberToObject(raiz, "encendido_s", segundos_encendido());
    cJSON_AddNumberToObject(raiz, "memoria_libre", esp_get_free_heap_size());
    cJSON_AddNumberToObject(raiz, "rssi", wifi_rssi());
    cJSON_AddNumberToObject(raiz, "wifi_reintentos", reintentos);
    cJSON_AddStringToObject(raiz, "puerta", p.estado);
    cJSON_AddBoolToObject(raiz, "puerta_fija", p.fija);
    cJSON_AddNumberToObject(raiz, "aperturas", p.aperturas);
    cJSON_AddNumberToObject(raiz, "obstaculos", p.obstaculos);
    cJSON_AddNumberToObject(raiz, "lecturas_total", total);
    cJSON_AddNumberToObject(raiz, "lecturas_pendientes", pendientes);
    cJSON_AddNumberToObject(raiz, "rfid_interrupciones", rfid_irq_contador);

    char *texto = cJSON_PrintUnformatted(raiz);
    cJSON_Delete(raiz);
    if (texto) {
        esp_mqtt_client_publish(cliente_mqtt, TOPICO_TELEMETRIA, texto, 0, 1, 0);
        free(texto);
    }
}

static void tarea_telemetria(void *arg)
{
    ESP_LOGI(TAG, "tarea_telemetria en nucleo %d", xPortGetCoreID());
    int ciclos = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (!mqtt_esta_conectado()) {
            continue;
        }

        // Lecturas pendientes del registro (hasta 10 por vuelta)
        registro_t r;
        for (int i = 0; i < 10 && registro_pendiente(&r); i++) {
            cJSON *o = registro_a_json(&r);
            cJSON_AddStringToObject(o, "dispositivo", CONFIG_DISPOSITIVO_NOMBRE);
            char *texto = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            if (texto == NULL) {
                break;
            }
            int id = esp_mqtt_client_publish(cliente_mqtt, TOPICO_REGISTRO,
                                             texto, 0, 1, 0);
            free(texto);
            if (id < 0) {
                break;              // sin conexion: se reintenta despues
            }
            registro_marcar_enviado(r.seq);
        }

        if (++ciclos >= 6) {
            ciclos = 0;
            publicar_telemetria();
        }
    }
}

// ===========================================================================
//  Logica de acceso (tarea_rfid, nucleo 1)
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
    if (!mqtt_esta_conectado()) {
        ESP_LOGW(TAG, "ACCESO DENEGADO - sin conexion con el servidor");
        registro_agregar(uid_texto, "denegado", "", "Sin conexion con el servidor");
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
        registro_agregar(uid_texto, "denegado", "", "No se pudo enviar la lectura");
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
            registro_agregar(uid_texto, "permitido", r.nombre, r.rol);
            indicar_permitido();
        } else {
            ESP_LOGW(TAG, "ACCESO DENEGADO - %s", r.motivo);
            registro_agregar(uid_texto, "denegado", r.nombre, r.motivo);
            indicar_denegado();
        }
        return;
    }

    ESP_LOGW(TAG, "ACCESO DENEGADO - el servidor no respondio a tiempo");
    registro_agregar(uid_texto, "denegado", "", "El servidor no respondio");
    indicar_denegado();
}

static void tarea_rfid(void *arg)
{
    ESP_LOGI(TAG, "tarea_rfid en nucleo %d", xPortGetCoreID());
    rfid_init();     // instala la ISR en ESTE nucleo (1)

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

// ===========================================================================
//  Programa principal: crea los objetos de IPC y las tareas en cada nucleo
// ===========================================================================

void app_main(void)
{
    motor_pines_seguros();     // primero: que el motor no de tirones

    ESP_LOGI(TAG, "SISTEMA DE CONTROL DE ACCESO - firmware %s",
             FIRMWARE_VERSION);

    // Hora local para el registro (se sincroniza por SNTP al tener Wi-Fi)
    setenv("TZ", CONFIG_ZONA_HORARIA, 1);
    tzset();

    // Objetos de comunicacion entre tareas y nucleos
    grupo_red       = xEventGroupCreate();
    mutex_puerta    = xSemaphoreCreateMutex();
    mutex_red       = xSemaphoreCreateMutex();
    mutex_registro  = xSemaphoreCreateMutex();
    sem_rfid_irq    = xSemaphoreCreateBinary();
    cola_respuestas = xQueueCreate(4, sizeof(respuesta_t));
    cola_wifi       = xQueueCreate(8, sizeof(evento_wifi_t));

    // NVS principal: calibracion del Wi-Fi y configuracion de la puerta
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    CHECK(err);

    registro_iniciar();        // particion "registro": lecturas de tarjetas
    config_cargar();           // contadores y modo fijo de la puerta

    leds_iniciar();
    motor_iniciar();           // tarea_puerta  -> nucleo 1
    wifi_iniciar();            // tarea_wifi    -> nucleo 0 (luego MQTT y web)

    xTaskCreatePinnedToCore(tarea_telemetria, "telemetria", 4096, NULL, 4,
                            NULL, NUCLEO_RED);
    xTaskCreatePinnedToCore(tarea_rfid, "rfid", 6144, NULL, 6, NULL,
                            NUCLEO_LOGICA);

    ESP_LOGI(TAG, "Sistema preparado (red en nucleo %d, logica en nucleo %d)",
             NUCLEO_RED, NUCLEO_LOGICA);
}
