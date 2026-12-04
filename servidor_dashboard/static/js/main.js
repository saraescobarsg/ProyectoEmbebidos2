// main.js - Interacción básica del dashboard.
// Por ahora solo abre y cierra el menú lateral en pantallas pequeñas.

const sidebar = document.getElementById("sidebar");
const fondoMenu = document.getElementById("fondo-menu");
const btnMenu = document.getElementById("btn-menu");

// Abre o cierra el menú agregando/quitando clases CSS
function alternarMenu() {
    sidebar.classList.toggle("abierto");
    fondoMenu.classList.toggle("visible");
}

btnMenu.addEventListener("click", alternarMenu);
fondoMenu.addEventListener("click", alternarMenu); // tocar fuera también cierra

// Confirmación antes de acciones peligrosas (por ejemplo, eliminar un usuario).
// Cualquier formulario con el atributo data-confirmar pedirá confirmación.
document.querySelectorAll("form[data-confirmar]").forEach(function (formulario) {
    formulario.addEventListener("submit", function (evento) {
        if (!confirm(formulario.dataset.confirmar)) {
            evento.preventDefault(); // el usuario canceló: no se envía
        }
    });
});

// Recarga automática para ver lecturas nuevas del ESP32 sin presionar F5.
// Solo en las páginas que lo piden (atributo data-autorecarga en <body>).
// No recarga si estás escribiendo en un campo, para no borrarte lo escrito.
const segundosRecarga = parseInt(document.body.dataset.autorecarga, 10);
if (segundosRecarga > 0) {
    setInterval(function () {
        const activo = document.activeElement;
        if (activo && (activo.tagName === "INPUT" || activo.tagName === "SELECT")) {
            return;
        }
        location.reload();
    }, segundosRecarga * 1000);
}
