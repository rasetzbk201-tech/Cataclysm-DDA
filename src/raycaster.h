#pragma once
#ifndef CATA_SRC_RAYCASTER_H
#define CATA_SRC_RAYCASTER_H

// Vista en primera persona estilo dungeon crawler (Eye of the Beholder).
// Raycasting DDA sobre las casillas del mapa del nivel z del jugador.
// Paredes de color sólido, giro de 45 grados sin gastar turno, avanzar/retroceder
// según la mirada, tecla para alternar con la vista 2D y sprites (monstruos, NPC
// y objetos del suelo) tomados del tileset.

#include <string>
#include <vector>

#include "coordinates.h"

#if defined(TILES)
#include "sdl_geometry.h"
#include "sdl_wrappers.h"
#endif

enum action_id : int;
class cata_tiles;

namespace first_person
{

// true si la vista en primera persona está activada
bool is_enabled();

// Dirección de la mirada: 0 = norte, 1 = noreste, 2 = este ... 7 = noroeste
int get_facing();

// Procesa las acciones propias de la primera persona.
// Devuelve true si la acción quedó resuelta y NO debe gastar turno
// (alternar vista, girar). Para avanzar/retroceder convierte `act`
// en la acción de movimiento correspondiente y devuelve false, así el
// juego la procesa como un paso normal (con su costo de turno).
bool handle_action( action_id &act );

// Modo mirar/apuntar con la primera persona activada: convierte un movimiento del
// cursor (arriba/abajo/izquierda/derecha del mapa) en uno relativo a hacia dónde
// mira la cámara. "Arriba" mueve el cursor hacia adelante.
// No hace nada si la primera persona está desactivada o no se está mirando/apuntando.
void rotate_cursor_delta( tripoint_rel_ms &delta );

// Acciones de la primera persona dentro de mirar y apuntar: H/L giran la cámara y K/J la
// adelantan o retrasan, sin mover al personaje. Devuelve true si la acción era una de
// ellas y la primera persona está activa (ya quedó resuelta).
bool handle_cursor_action( const std::string &action );

// Mirando con la primera persona: casilla cuya información debe mostrar el panel de "mirar".
// Es la casilla del cursor, salvo que la cámara no esté sobre una criatura y enfoque otra al
// frente (o una pared): entonces es esa. Fuera de ese caso devuelve `lp` sin cambios.
tripoint_bub_ms look_info_cell( const tripoint_bub_ms &lp );

#if defined(TILES)
// Lo que el juego pide marcar encima del mapa mientras se mira o se apunta
// (cata_tiles lo recoge antes de dibujar sus propias animaciones).
struct overlay_data {
    std::vector<tripoint_bub_ms> cursors;     // cursor de "mirar"
    std::vector<tripoint_bub_ms> highlights;  // casillas resaltadas
    std::vector<tripoint_bub_ms> line;        // trayectoria de apuntado/lanzamiento
    bool line_is_target = false;              // true = línea de apuntado, false = estela
    tripoint_bub_ms line_pos;                 // casilla objetivo de la línea
    std::string line_endpoint_id;             // sprite del extremo de la línea
};

// Dibuja la vista en primera persona dentro de `area`.
// Devuelve false (sin dibujar nada) si la vista está desactivada o no se puede usar
// (por ejemplo al mirar otro nivel en z).
bool draw_view( cata_tiles &tiles, const SDL_Renderer_Ptr &renderer,
                const GeometryRenderer_Ptr &geometry, const SDL_Rect &area,
                const overlay_data &overlay );
#endif

} // namespace first_person

#endif // CATA_SRC_RAYCASTER_H
