-- schema.sql - Estructura de la base de datos SQLite.
-- "IF NOT EXISTS" hace que se pueda ejecutar varias veces sin borrar datos.

-- Personas autorizadas y su tarjeta RFID
CREATE TABLE IF NOT EXISTS usuarios (
    id         INTEGER PRIMARY KEY AUTOINCREMENT,
    nombre     TEXT    NOT NULL,
    uid        TEXT    NOT NULL UNIQUE,      -- UNIQUE: la BD rechaza UID repetidos
    rol        TEXT    NOT NULL,
    activo     INTEGER NOT NULL DEFAULT 1,   -- 1 = activo, 0 = desactivado
    creado_en  TEXT    NOT NULL DEFAULT (datetime('now', 'localtime'))
);

-- Cada lectura de tarjeta en el lector (se llenará cuando conectemos el ESP32).
-- Guardamos una copia del nombre para que el historial no se pierda
-- aunque el usuario se elimine después.
CREATE TABLE IF NOT EXISTS accesos (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    fecha_hora      TEXT NOT NULL DEFAULT (datetime('now', 'localtime')),
    uid             TEXT NOT NULL,
    nombre_usuario  TEXT,                    -- NULL si la tarjeta no está registrada
    resultado       TEXT NOT NULL CHECK (resultado IN ('permitido', 'denegado')),
    motivo          TEXT,                    -- motivo del rechazo, si aplica
    origen          TEXT NOT NULL DEFAULT 'esp32'  -- 'esp32' = lectura real, 'demo' = dato de demostración
);
