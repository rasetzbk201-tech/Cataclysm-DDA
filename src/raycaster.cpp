#include "raycaster.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#include "action.h"
#include "avatar.h"
#include "character.h"
#include "creature.h"
#include "creature_tracker.h"
#include "coordinates.h"
#include "enums.h"
#include "game.h"
#include "item.h"
#include "level_cache.h"
#include "lightmap.h"
#include "map.h"
#include "map_memory.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "messages.h"
#include "monster.h"
#include "mtype.h"
#include "options.h"
#include "point.h"
#include "string_formatter.h"
#include "type_id.h"
#include "units_utility.h"
#include "veh_type.h"
#include "vehicle.h"
#include "vpart_position.h"

#if defined(TILES)
#include "cata_tiles.h"
#include "sdl_utils.h"
#endif

#if defined(__ANDROID__)
// Definida en sdltiles.cpp: agrega a la barra de acceso rápido la tecla
// asignada a la acción.
extern bool add_best_key_for_action_to_quick_shortcuts( action_id action,
        const std::string &category, bool back );
// Definida en sdltiles.cpp: quita de la barra de acceso rápido la tecla de la acción.
extern void remove_action_from_quick_shortcuts( action_id action, const std::string &category );
#endif

namespace first_person
{

namespace
{

bool enabled = false;
int facing = 0; // 0 = norte, en sentido horario de a 45 grados

// Mirar/apuntar: mientras hay un cursor en pantalla las flechas se interpretan
// respecto a la mirada actual de la cámara.
bool cursor_active = false;

// En mirar/apuntar, K/J adelantan (+) o retrasan (-) la cámara esas casillas respecto de
// su posición base, siguiendo la dirección de la mirada. El jugador no se mueve.
int dolly_steps = 0;
constexpr int max_dolly = 12;
// Apuntar: al elegir objetivo la cámara se coloca frente a él, mirándolo desde el lado del
// tirador (una vez por sesión: después se puede girar a mano) y a `aim_pullback` casillas
// de distancia, para que se vea. K la acerca hasta quedar encima del objetivo.
bool aim_initialized = false;
bool aiming_now = false;
constexpr int aim_pullback = 2;
// Para devolver la cámara al jugador cuando éste cambia de casilla
bool last_player_pos_valid = false;
tripoint_bub_ms last_player_pos;

// Desplazamiento en casillas para cada una de las 8 direcciones.
// En CDDA la y crece hacia el sur.
constexpr std::array<point, 8> facing_delta = {{
        point( 0, -1 ), point( 1, -1 ), point( 1, 0 ), point( 1, 1 ),
        point( 0, 1 ), point( -1, 1 ), point( -1, 0 ), point( -1, -1 )
    }
};

const char *facing_name( int f )
{
    static const std::array<const char *, 8> names = {{
            "norte", "noreste", "este", "sureste", "sur", "suroeste", "oeste", "noroeste"
        }
    };
    return names[( ( f % 8 ) + 8 ) % 8];
}

void request_redraw()
{
    if( g ) {
        g->invalidate_main_ui_adaptor();
    }
}

#if defined(__ANDROID__)
// Quita los botones de girar y avanzar/retroceder de todas las barras de acceso rápido
// (juego normal, mirar y apuntar). El botón de alternar la vista se queda.
void remove_android_shortcuts()
{
    for( const char *category : { "DEFAULTMODE", "LOOK", "TARGET" } ) {
        remove_action_from_quick_shortcuts( ACTION_FP_TURN_LEFT, category );
        remove_action_from_quick_shortcuts( ACTION_FP_TURN_RIGHT, category );
        remove_action_from_quick_shortcuts( ACTION_FP_FORWARD, category );
        remove_action_from_quick_shortcuts( ACTION_FP_BACK, category );
    }
}

void add_android_shortcuts()
{
    // Al entrar en primera persona, deja a mano girar y avanzar/retroceder.
    // 'back' = false para que queden al frente de la barra.
    add_best_key_for_action_to_quick_shortcuts( ACTION_FP_BACK, "DEFAULTMODE", false );
    add_best_key_for_action_to_quick_shortcuts( ACTION_FP_FORWARD, "DEFAULTMODE", false );
    add_best_key_for_action_to_quick_shortcuts( ACTION_FP_TURN_RIGHT, "DEFAULTMODE", false );
    add_best_key_for_action_to_quick_shortcuts( ACTION_FP_TURN_LEFT, "DEFAULTMODE", false );
    add_best_key_for_action_to_quick_shortcuts( ACTION_FP_TOGGLE, "DEFAULTMODE", false );
}
#endif

// Posición de la cámara: la base (jugador o cursor) adelantada o retrasada `steps` casillas
// en la dirección de la mirada, sin atravesar casillas que bloquean la vista.
// `applied` devuelve cuántas casillas se pudieron recorrer (con su signo).
tripoint_bub_ms dolly_camera( const level_cache &ch, const tripoint_bub_ms &base, int steps,
                              int &applied )
{
    const int sign = steps >= 0 ? 1 : -1;
    const point step = facing_delta[facing];
    tripoint_bub_ms cam = base;
    applied = 0;
    for( int i = 0; i < std::abs( steps ); i++ ) {
        const int nx = cam.x() + step.x * sign;
        const int ny = cam.y() + step.y * sign;
        if( nx < 0 || ny < 0 || nx >= MAPSIZE_X || ny >= MAPSIZE_Y ||
            !ch.transparent_cache_wo_fields[nx][ny] ) {
            break; // no se atraviesan paredes
        }
        cam = tripoint_bub_ms( nx, ny, base.z() );
        applied += sign;
    }
    return cam;
}

// Lo que la cámara enfoca: yendo hacia adelante desde `cam`, la primera criatura que el
// jugador ve o la primera casilla que bloquea la vista (pared, puerta cerrada...).
std::optional<tripoint_bub_ms> focus_cell( const map &here, avatar &you, const level_cache &ch,
        const tripoint_bub_ms &cam )
{
    const point step = facing_delta[facing];
    for( int k = 1; k <= 12; k++ ) {
        const int x = cam.x() + step.x * k;
        const int y = cam.y() + step.y * k;
        if( x < 0 || y < 0 || x >= MAPSIZE_X || y >= MAPSIZE_Y ) {
            break;
        }
        const lit_level ll = ch.visibility_cache[x][y];
        if( ll != lit_level::LOW && ll != lit_level::LIT && ll != lit_level::BRIGHT ) {
            break; // lo que no se ve no se describe
        }
        const tripoint_bub_ms p( x, y, cam.z() );
        Creature *critter = get_creature_tracker().creature_at( p, true );
        if( critter != nullptr && !critter->is_avatar() && you.sees( here, *critter ) ) {
            return p;
        }
        if( !ch.transparent_cache_wo_fields[x][y] ) {
            return p;
        }
    }
    return std::nullopt;
}

} // namespace

bool is_enabled()
{
    return enabled;
}

int get_facing()
{
    return facing;
}

tripoint_bub_ms look_info_cell( const tripoint_bub_ms &lp )
{
    if( !enabled || !cursor_active || aiming_now ) {
        return lp;
    }
    map &here = get_map();
    avatar &you = get_avatar();
    if( lp.z() != you.pos_bub( here ).z() || lp.x() < 0 || lp.y() < 0 || lp.x() >= MAPSIZE_X ||
        lp.y() >= MAPSIZE_Y ) {
        return lp;
    }
    // Con la cámara encima de una criatura, se describe esa criatura (el cursor)
    Creature *under = get_creature_tracker().creature_at( lp, true );
    if( under != nullptr && !under->is_avatar() && you.sees( here, *under ) ) {
        return lp;
    }
    // Si no, se describe lo que la cámara enfoca al frente
    const level_cache &ch = here.access_cache( lp.z() );
    int applied = 0;
    const tripoint_bub_ms cam = dolly_camera( ch, lp, dolly_steps, applied );
    const std::optional<tripoint_bub_ms> focus = focus_cell( here, you, ch, cam );
    return focus ? *focus : lp;
}

bool handle_cursor_action( const std::string &action )
{
    if( !enabled || action.compare( 0, 3, "fp_" ) != 0 ) {
        return false;
    }
    if( action == "fp_turn_left" ) {
        facing = ( facing + 7 ) % 8;
    } else if( action == "fp_turn_right" ) {
        facing = ( facing + 1 ) % 8;
    } else if( action == "fp_forward" ) {
        dolly_steps = std::min( dolly_steps + 1, max_dolly );
    } else if( action == "fp_back" ) {
        dolly_steps = std::max( dolly_steps - 1, -max_dolly );
    } else {
        return false;
    }
    request_redraw();
    return true;
}

void rotate_cursor_delta( tripoint_rel_ms &delta )
{
    if( !enabled || !cursor_active || ( delta.x() == 0 && delta.y() == 0 ) ) {
        return;
    }
    const int sx = ( delta.x() > 0 ) - ( delta.x() < 0 );
    const int sy = ( delta.y() > 0 ) - ( delta.y() < 0 );
    const int mag = std::max( std::abs( delta.x() ), std::abs( delta.y() ) );
    for( int i = 0; i < 8; i++ ) {
        if( facing_delta[i].x == sx && facing_delta[i].y == sy ) {
            const point &rotated = facing_delta[( i + facing ) % 8];
            delta.x() = rotated.x * mag;
            delta.y() = rotated.y * mag;
            return;
        }
    }
}

bool handle_action( action_id &act )
{
#if defined(__ANDROID__)
    // Al empezar, si la primera persona está apagada, no deben quedar sus botones
    // en la barra (pudieron guardarse de una sesión anterior).
    static bool shortcuts_checked = false;
    if( !shortcuts_checked ) {
        shortcuts_checked = true;
        if( !enabled ) {
            remove_android_shortcuts();
        }
    }
#endif
    switch( act ) {
        case ACTION_FP_TOGGLE:
            enabled = !enabled;
            dolly_steps = 0;
            if( enabled ) {
                add_msg( m_info, string_format( "Vista en primera persona (mirando al %s).",
                                                facing_name( facing ) ) );
#if defined(__ANDROID__)
                add_android_shortcuts();
#endif
            } else {
                add_msg( m_info, std::string( "Vista 2D." ) );
#if defined(__ANDROID__)
                remove_android_shortcuts();
#endif
            }
            request_redraw();
            return true; // no gasta turno

        case ACTION_FP_TURN_LEFT:
        case ACTION_FP_TURN_RIGHT:
            if( !enabled ) {
                return true; // en la vista 2D estas teclas no se usan
            }
            facing = ( facing + ( act == ACTION_FP_TURN_RIGHT ? 1 : 7 ) ) % 8;
            dolly_steps = 0;
            add_msg( m_info, string_format( "Mirando al %s.", facing_name( facing ) ) );
            request_redraw();
            return true; // girar la cámara no gasta turno

        case ACTION_FP_FORWARD:
        case ACTION_FP_BACK: {
            if( !enabled ) {
                return true; // en la vista 2D estas teclas no se usan
            }
            dolly_steps = 0;
            point d = facing_delta[facing];
            if( act == ACTION_FP_BACK ) {
                d = point( -d.x, -d.y );
            }
            // Se convierte en el paso normal en esa dirección: el juego
            // aplica el costo de movimiento, correr/agacharse, puertas, etc.
            // iso_rotate::yes deshace la rotación que el juego aplica en
            // tilesets isométricos, así el paso siempre coincide con la mirada.
            act = get_movement_action_from_delta( tripoint_rel_ms( d.x, d.y, 0 ), iso_rotate::yes );
            return false;
        }

        default:
            return false;
    }
}

#if defined(TILES)

namespace
{

SDL_Color scale_color( const SDL_Color &c, double f )
{
    f = std::clamp( f, 0.0, 1.0 );
    return SDL_Color{
        static_cast<Uint8>( c.r * f ),
        static_cast<Uint8>( c.g * f ),
        static_cast<Uint8>( c.b * f ),
        255
    };
}

SDL_Color to_gray( const SDL_Color &c )
{
    const Uint8 v = static_cast<Uint8>( ( c.r * 30 + c.g * 59 + c.b * 11 ) / 100 );
    return SDL_Color{ v, v, v, 255 };
}

SDL_Color lerp_color( const SDL_Color &a, const SDL_Color &b, double t )
{
    t = std::clamp( t, 0.0, 1.0 );
    return SDL_Color{
        static_cast<Uint8>( a.r + ( b.r - a.r ) * t ),
        static_cast<Uint8>( a.g + ( b.g - a.g ) * t ),
        static_cast<Uint8>( a.b + ( b.b - a.b ) * t ),
        255
    };
}

// Evita que una pared de color muy oscuro (p. ej. negro) se pierda en el fondo.
SDL_Color ensure_visible( SDL_Color c )
{
    const int brightest = std::max( { c.r, c.g, c.b } );
    if( brightest < 90 ) {
        const int add = 90 - brightest;
        c.r = static_cast<Uint8>( std::min( 255, c.r + add ) );
        c.g = static_cast<Uint8>( std::min( 255, c.g + add ) );
        c.b = static_cast<Uint8>( std::min( 255, c.b + add ) );
    }
    c.a = 255;
    return c;
}

// Color sólido de una casilla que bloquea la visión y que el jugador ve ahora.
// Usa el color del símbolo del mueble/terreno (el mismo del modo ASCII).
SDL_Color seen_wall_color( const map &here, const tripoint_bub_ms &p )
{
    if( here.has_furn( p ) ) {
        const furn_id f = here.furn( p );
        if( !f->transparent ) {
            return ensure_visible( curses_color_to_SDL( f->color() ) );
        }
    }
    const ter_id t = here.ter( p );
    if( !t->transparent ) {
        return ensure_visible( curses_color_to_SDL( t->color() ) );
    }
    // Lo opaco que no es mueble ni terreno: partes de vehículo (puertas, paneles...)
    return SDL_Color{ 110, 120, 140, 255 };
}

bool is_seen( lit_level ll )
{
    // Igual que map::get_visibility: LOW, LIT y BRIGHT se ven con claridad.
    return ll == lit_level::LOW || ll == lit_level::LIT || ll == lit_level::BRIGHT;
}

// ¿La memoria del jugador recuerda en esa casilla algo que tapa la vista?
// Si es así devuelve el id del mueble o terreno recordado y su categoría.
bool remembered_wall( const avatar &you, const tripoint_abs_ms &p, std::string &id,
                      TILE_CATEGORY &category )
{
    const memorized_tile &mt = you.get_memorized_tile( p );
    const std::string &dec = mt.get_dec_id();
    if( !dec.empty() ) {
        const furn_str_id fid( dec );
        if( fid.is_valid() && !fid->transparent ) {
            id = dec;
            category = TILE_CATEGORY::FURNITURE;
            return true;
        }
    }
    const std::string &ter = mt.get_ter_id();
    if( !ter.empty() ) {
        const ter_str_id tid( ter );
        if( tid.is_valid() && !tid->transparent ) {
            id = ter;
            category = TILE_CATEGORY::TERRAIN;
            return true;
        }
    }
    return false;
}

// Parte de vehículo que se ve en una casilla: el vehículo, el id de su sprite ("vp_...")
// y su variante. Devuelve false si en la casilla no hay parte de vehículo.
bool vehicle_part_sprite( const level_cache &ch, const map &here, const tripoint_bub_ms &p,
                          const vehicle *&veh, std::string &id, std::string &variant,
                          int &rotation, SDL_Color &color )
{
    if( !ch.get_veh_in_active_range() || !ch.get_veh_exists_at( p ) ) {
        return false;
    }
    const optional_vpart_position ovp = here.veh_at( p );
    if( !ovp ) {
        return false;
    }
    const vpart_display vd = ovp->vehicle().get_display_of_tile( ovp->mount_pos() );
    if( vd.id.is_null() ) {
        return false;
    }
    veh = &ovp->vehicle();
    id = "vp_" + vd.id.str();
    variant = vd.variant.id;
    // La misma orientación que usa la vista 2D para girar los sprites de las piezas
    rotation = angle_to_dir4( units::from_degrees( 270 ) - veh->face.dir() );
    color = ensure_visible( curses_color_to_SDL( vd.color ) );
    return true;
}

// Textura de una pieza de vehículo opaca, con el giro que hay que darle y su color
struct veh_wall_texture {
    const texture *tex = nullptr;
    int rotation = 0;
    SDL_Color color{ 110, 120, 140, 255 };
};

enum class hit_kind : int {
    none,
    seen,
    memory
};

struct ray_hit {
    hit_kind kind = hit_kind::none;
    double dist = 0.0;
    int side = 0; // 0 = cara este/oeste, 1 = cara norte/sur
    point cell;
    SDL_Color color{ 0, 0, 0, 255 };
    const texture *tex = nullptr; // sprite del tileset para texturizar la pared (si hay)
    int tex_rot = 0;              // cuartos de vuelta del sprite (piezas de vehículo)
    bool backing = false;         // rellenar de color detrás del sprite (tapa los huecos)
    SDL_Color backing_color{ 0, 0, 0, 255 };
    double u = 0.0;               // columna de la textura, de 0 a 1
    bool dim = false;             // poca luz (se ve en gris)
    double light = 1.0;           // iluminación de la casilla (0.3 a 1)
};

// Aspecto de las casillas por las que se ve (ventanas, rejas, puertas abiertas): se
// dibujan como una lámina con la textura del tileset y el rayo sigue detrás de ellas.
struct glass_style {
    const texture *tex = nullptr; // nullptr = esa casilla no se dibuja
    double height = 1.0;          // 1.0 = alto de una pared
    Uint8 alpha = 255;
    int rot = 0;                  // cuartos de vuelta del sprite (piezas de vehículo)
};

struct glass_hit {
    double dist = 0.0;
    int side = 0;
    double u = 0.0;
    double light = 1.0;
    const glass_style *style = nullptr;
};

// Vértice del suelo o techo en coordenadas de cámara:
// a = distancia en la dirección de la mirada, b = desvío lateral (en unidades del plano
// de cámara, de modo que la columna de pantalla es b / a), (u, v) = punto del sprite (0 a 1).
struct proj_vertex {
    double a = 0.0;
    double b = 0.0;
    double u = 0.0;
    double v = 0.0;
};

// Recorta un polígono para quedarse con la parte a >= near_a (lo que está delante de la cámara)
void clip_near( const std::vector<proj_vertex> &in, std::vector<proj_vertex> &out, double near_a )
{
    out.clear();
    const size_t n = in.size();
    for( size_t i = 0; i < n; i++ ) {
        const proj_vertex &cur = in[i];
        const proj_vertex &nxt = in[( i + 1 ) % n];
        const bool cur_in = cur.a >= near_a;
        const bool nxt_in = nxt.a >= near_a;
        if( cur_in ) {
            out.push_back( cur );
        }
        if( cur_in != nxt_in ) {
            const double t = ( near_a - cur.a ) / ( nxt.a - cur.a );
            out.push_back( proj_vertex{ near_a, cur.b + ( nxt.b - cur.b ) * t,
                                        cur.u + ( nxt.u - cur.u ) * t, cur.v + ( nxt.v - cur.v ) * t } );
        }
    }
}

// Rellena una franja horizontal con un degradado en `bands` pasos.
void draw_gradient( const SDL_Renderer_Ptr &renderer, const GeometryRenderer_Ptr &geometry,
                    int x, int y, int w, int h, const SDL_Color &from, const SDL_Color &to,
                    int bands )
{
    if( h <= 0 || w <= 0 ) {
        return;
    }
    bands = std::max( 1, std::min( bands, h ) );
    for( int i = 0; i < bands; i++ ) {
        const int y0 = y + h * i / bands;
        const int y1 = y + h * ( i + 1 ) / bands;
        const double t = bands > 1 ? static_cast<double>( i ) / ( bands - 1 ) : 0.0;
        geometry->rect( renderer, SDL_Rect{ x, y0, w, y1 - y0 }, lerp_color( from, to, t ) );
    }
}

// Pequeña brújula arriba al centro: 8 puntos, el de la mirada resaltado.
void draw_compass( const SDL_Renderer_Ptr &renderer, const GeometryRenderer_Ptr &geometry,
                   const SDL_Rect &area, bool displaced )
{
    const int s = std::max( 3, area.h / 80 );
    const int radius = s * 3;
    const int cx = area.x + area.w / 2;
    const int cy = area.y + radius + s * 2;
    for( int i = 0; i < 8; i++ ) {
        const point d = facing_delta[i];
        const int px = cx + d.x * radius - s / 2;
        const int py = cy + d.y * radius - s / 2;
        const bool active = i == facing;
        const SDL_Color c = active ? SDL_Color{ 255, 220, 80, 255 } : SDL_Color{ 90, 90, 90, 255 };
        const int size = active ? s + 2 : s;
        geometry->rect( renderer, SDL_Rect{ px - ( size - s ) / 2, py - ( size - s ) / 2, size, size }, c );
    }
    // punto central (el jugador)
    // Punto central: gris normalmente, celeste si la cámara no está en el jugador
    geometry->rect( renderer, SDL_Rect{ cx - s / 2, cy - s / 2, s, s },
                    displaced ? SDL_Color{ 90, 210, 255, 255 } : SDL_Color{ 200, 200, 200, 255 } );
}

} // namespace

bool draw_view( cata_tiles &tiles, const SDL_Renderer_Ptr &renderer,
                const GeometryRenderer_Ptr &geometry, const SDL_Rect &area,
                const overlay_data &overlay )
{
    if( !enabled || area.w <= 0 || area.h <= 0 ) {
        return false;
    }

    map &here = get_map();
    avatar &you = get_avatar();
    // Si se está mirando otro nivel en z, la vista 2D es la que lo muestra.
    // (El desplazamiento en x/y de mirar y apuntar sí se admite: la cámara
    // sigue en el jugador y el cursor se marca dentro de la vista.)
    if( you.view_offset.z() != 0 ) {
        return false;
    }

    const tripoint_bub_ms player_pos = you.pos_bub( here );
    const int z = player_pos.z();
    if( player_pos.x() < 0 || player_pos.y() < 0 || player_pos.x() >= MAPSIZE_X ||
        player_pos.y() >= MAPSIZE_Y ) {
        return false;
    }
    const level_cache &ch = here.access_cache( z );

    // Si el jugador se movió (por cualquier medio), la cámara vuelve a su sitio
    if( !last_player_pos_valid || last_player_pos != player_pos ) {
        dolly_steps = 0;
    }
    last_player_pos = player_pos;
    last_player_pos_valid = true;

    // ---- Mirar / apuntar ----
    const bool aiming = !overlay.line.empty();
    if( overlay.cursors.empty() ) {
        if( cursor_active ) {
            dolly_steps = 0; // al salir del modo la cámara vuelve a su sitio
        }
        cursor_active = false;
        aim_initialized = false;
    } else if( !cursor_active ) {
        cursor_active = true;
        dolly_steps = 0;
        aim_initialized = false;
#if defined(__ANDROID__)
        // Girar y desplazar la cámara también desde los botones de acceso rápido
        const std::string category = aiming ? "TARGET" : "LOOK";
        add_best_key_for_action_to_quick_shortcuts( ACTION_FP_BACK, category, false );
        add_best_key_for_action_to_quick_shortcuts( ACTION_FP_FORWARD, category, false );
        add_best_key_for_action_to_quick_shortcuts( ACTION_FP_TURN_RIGHT, category, false );
        add_best_key_for_action_to_quick_shortcuts( ACTION_FP_TURN_LEFT, category, false );
#endif
    }
    aiming_now = cursor_active && aiming;
    const bool looking = cursor_active && !aiming;
    if( aiming_now && !aim_initialized ) {
        // Apuntar: la cámara mira hacia el objetivo, desde el lado del tirador
        const tripoint_bub_ms &cur = overlay.cursors.back();
        const int cdx = cur.x() - player_pos.x();
        const int cdy = cur.y() - player_pos.y();
        if( cur.z() == z && ( cdx != 0 || cdy != 0 ) ) {
            // 0 = norte, creciendo en sentido horario; se redondea a múltiplos de 45 grados
            const double angle = std::atan2( static_cast<double>( cdx ), static_cast<double>( -cdy ) );
            const int octant = static_cast<int>( std::lround( angle / 0.7853981633974483 ) );
            facing = ( ( octant % 8 ) + 8 ) % 8;
            dolly_steps = -aim_pullback;
            aim_initialized = true;
        }
    }

    // ---- Posición de la cámara ----
    // Mirar y apuntar: la cámara se mueve con el cursor (el objetivo), como si el personaje
    // caminara hasta allí (el personaje no se mueve). K/J la adelantan o retrasan por
    // casillas libres y H/L giran la mirada.
    tripoint_bub_ms cam_pos = player_pos;
    if( cursor_active ) {
        const tripoint_bub_ms &cur = overlay.cursors.back();
        if( cur.z() == z && cur.x() >= 0 && cur.y() >= 0 && cur.x() < MAPSIZE_X &&
            cur.y() < MAPSIZE_Y ) {
            cam_pos = cur;
        }
    }
    {
        int applied = 0;
        cam_pos = dolly_camera( ch, cam_pos, dolly_steps, applied );
        dolly_steps = applied;
    }
    const tripoint_bub_ms pos = cam_pos; // a partir de aquí `pos` es la cámara
    const bool displaced = pos.x() != player_pos.x() || pos.y() != player_pos.y();

    // Iluminación real de una casilla, tomada del mapa de luz del juego: de 0.3 (apenas la
    // luz ambiente mínima) a 1.0 (a plena luz o con una fuente de luz fuerte).
    const auto light_at = [&]( int cx, int cy ) {
        const double lm = ch.lm[cx][cy].max();
        return std::clamp( 0.3 + 0.7 * ( lm - LIGHT_AMBIENT_LOW ) /
                           ( LIGHT_AMBIENT_LIT - LIGHT_AMBIENT_LOW ), 0.3, 1.0 );
    };

    // ---- Fondo: techo (o cielo) y suelo ----
    const bool outside = ch.outside_cache[pos.x()][pos.y()];
    const bool low_light = ch.visibility_cache[pos.x()][pos.y()] == lit_level::LOW;
    const double ambient = low_light ? 0.55 : 1.0;
    const int horizon = area.y + area.h / 2;

    const SDL_Color top_color = outside ? SDL_Color{ 40, 55, 85, 255 } : SDL_Color{ 45, 42, 40, 255 };
    const SDL_Color floor_near = SDL_Color{ 80, 72, 62, 255 };
    const SDL_Color far_color = SDL_Color{ 8, 8, 10, 255 };

    geometry->rect( renderer, area, SDL_Color{ 0, 0, 0, 255 } );
    draw_gradient( renderer, geometry, area.x, area.y, area.w, horizon - area.y,
                   scale_color( top_color, ambient ), far_color, 16 );
    draw_gradient( renderer, geometry, area.x, horizon, area.w, area.y + area.h - horizon,
                   far_color, scale_color( floor_near, ambient ), 16 );

    // ---- Opciones: campo de visión, calidad y distancia (menú Gráficos > Primera persona) ----
    struct quality_settings {
        int columns;      // rayos (columnas de pared) por cuadro
        int floor_range;  // alcance máximo del suelo y el techo, en casillas
        int sprite_range; // alcance máximo de sprites y marcadores
        int sub_near;     // subdivisiones del suelo cerca de la cámara (menos de 4 casillas)
        int sub_mid;      // ... a media distancia (4 a 9)
        int sub_far;      // ... algo lejos (9 a 15)
        bool ceiling;     // techo texturizado
    };
    const std::string quality_name = get_option<std::string>( "FP_QUALITY" );
    quality_settings quality{ 320, 18, 20, 6, 3, 2, true }; // alta
    if( quality_name == "low" ) {
        quality = quality_settings{ 160, 10, 12, 2, 1, 1, false };
    } else if( quality_name == "medium" ) {
        quality = quality_settings{ 240, 14, 16, 4, 2, 1, true };
    } else if( quality_name == "ultra" ) {
        quality = quality_settings{ 480, 24, 24, 8, 4, 3, true };
    }
    const int draw_distance = std::clamp( get_option<int>( "FP_DISTANCE" ), 8, MAX_VIEW_DISTANCE );
    const double fov_degrees = std::clamp( static_cast<double>( get_option<int>( "FP_FOV" ) ), 40.0, 110.0 );

    // ---- Cámara ----
    const point fd = facing_delta[facing];
    const double len = std::sqrt( static_cast<double>( fd.x * fd.x + fd.y * fd.y ) );
    const double dir_x = fd.x / len;
    const double dir_y = fd.y / len;
    // Plano de cámara perpendicular a la mirada (hacia la derecha en pantalla).
    // 0.66 da un campo de visión de unos 66 grados.
    // El plano de cámara es tan( campo de visión / 2 ): 67 grados dan 0.66 (el valor original)
    const double fov_plane = std::tan( fov_degrees * 3.14159265358979323846 / 360.0 );
    const double plane_x = -dir_y * fov_plane;
    const double plane_y = dir_x * fov_plane;

    const double pos_x = pos.x() + 0.5;
    const double pos_y = pos.y() + 0.5;
    const double max_dist = draw_distance;
    const int max_steps = draw_distance * 3;

    // Ancho de cada columna en píxeles: ~320 rayos por cuadro alcanzan y
    // mantienen bajo el costo en el celular.
    const int col_w = std::max( 1, area.w / quality.columns );

    // ---- Suelo y techo con textura ----
    // Cada casilla vista (o recordada) se proyecta con perspectiva y se rellena con el sprite
    // de su terreno: el suelo abajo y, si la casilla está bajo techo, el mismo sprite más
    // oscuro arriba. Solo se dibujan casillas que el jugador ve o recuerda.
    {
        const double det = dir_x * plane_y - plane_x * dir_y;
        const double half_h = area.h / 2.0;
        constexpr double near_a = 0.25;
        const int floor_range = std::min( quality.floor_range, draw_distance );
        // Margen (en unidades del plano de cámara) para no descartar casillas a medio salir
        const double edge_margin = 0.8 / fov_plane;
        std::unordered_map<int, const texture *> floor_tex_cache;
        std::unordered_map<std::string, const texture *> floor_mem_cache;
        std::vector<SDL_Vertex> verts;
        std::vector<int> indices;
        std::vector<proj_vertex> poly;
        std::vector<proj_vertex> clipped;

        for( int dy = -floor_range; dy <= floor_range; dy++ ) {
            for( int dx = -floor_range; dx <= floor_range; dx++ ) {
                const int cx = pos.x() + dx;
                const int cy = pos.y() + dy;
                if( cx < 0 || cy < 0 || cx >= MAPSIZE_X || cy >= MAPSIZE_Y ) {
                    continue;
                }
                // Centro de la casilla en coordenadas de cámara, para descartar las que no se ven
                const double center_a = ( dx * plane_y - plane_x * dy ) / det;
                const double center_b = ( dir_x * dy - dir_y * dx ) / det;
                if( center_a < -0.6 || center_a > floor_range ||
                    ( center_a > 0.5 && std::abs( center_b ) - edge_margin > center_a ) ) {
                    continue;
                }

                const tripoint_bub_ms p( cx, cy, z );
                const texture *tex = nullptr;
                double light = 1.0;
                if( is_seen( ch.visibility_cache[cx][cy] ) ) {
                    if( !ch.transparent_cache_wo_fields[cx][cy] ) {
                        continue; // bajo una pared o un mueble opaco
                    }
                    const ter_id t = here.ter( p );
                    auto it = floor_tex_cache.find( t.to_i() );
                    if( it == floor_tex_cache.end() ) {
                        it = floor_tex_cache.emplace( t.to_i(), tiles.get_fp_floor_texture( t->id.str(),
                                                      TILE_CATEGORY::TERRAIN ) ).first;
                    }
                    tex = it->second;
                    light = light_at( cx, cy );
                } else {
                    // No se ve ahora: solo si el jugador recuerda un terreno por el que se ve
                    const memorized_tile &mt = you.get_memorized_tile( here.get_abs( p ) );
                    const std::string &ter = mt.get_ter_id();
                    if( ter.empty() ) {
                        continue;
                    }
                    auto it = floor_mem_cache.find( ter );
                    if( it == floor_mem_cache.end() ) {
                        const ter_str_id tid( ter );
                        const texture *found = nullptr;
                        if( tid.is_valid() && tid->transparent ) {
                            found = tiles.get_fp_floor_texture( ter, TILE_CATEGORY::TERRAIN );
                        }
                        it = floor_mem_cache.emplace( ter, found ).first;
                    }
                    tex = it->second;
                    light = 0.35;
                }
                if( tex == nullptr ) {
                    continue;
                }

                const bool has_roof = !ch.outside_cache[cx][cy];
                // Más subdivisiones cerca de la cámara para que la textura no se deforme
                const int n = center_a < 4.0 ? quality.sub_near : center_a < 9.0 ? quality.sub_mid :
                              center_a < 15.0 ? quality.sub_far : 1;
                for( int pass = 0; pass < ( has_roof && quality.ceiling ? 2 : 1 ); pass++ ) {
                    const bool ceiling = pass == 1;
                    verts.clear();
                    indices.clear();
                    for( int i = 0; i < n; i++ ) {
                        for( int j = 0; j < n; j++ ) {
                            const double ss[4] = { static_cast<double>( i ) / n, ( i + 1.0 ) / n,
                                                   ( i + 1.0 ) / n, static_cast<double>( i ) / n };
                            const double tt[4] = { static_cast<double>( j ) / n, static_cast<double>( j ) / n,
                                                   ( j + 1.0 ) / n, ( j + 1.0 ) / n };
                            poly.clear();
                            for( int k = 0; k < 4; k++ ) {
                                // La casilla ocupa de dx - 0.5 a dx + 0.5 respecto de la cámara
                                const double xr = dx - 0.5 + ss[k];
                                const double yr = dy - 0.5 + tt[k];
                                poly.push_back( proj_vertex{ ( xr * plane_y - plane_x * yr ) / det,
                                                             ( dir_x * yr - dir_y * xr ) / det, ss[k], tt[k] } );
                            }
                            clip_near( poly, clipped, near_a );
                            if( clipped.size() < 3 ) {
                                continue;
                            }
                            const int base = static_cast<int>( verts.size() );
                            for( const proj_vertex &pv : clipped ) {
                                SDL_Vertex v;
                                v.position.x = static_cast<float>( area.x + ( pv.b / pv.a + 1.0 ) * 0.5 * area.w );
                                const double offset = half_h / pv.a;
                                v.position.y = static_cast<float>( ceiling ? horizon - offset : horizon + offset );
                                const double fog = std::max( 0.18, 1.0 / ( 1.0 + pv.a * 0.12 ) );
                                const double sh = std::clamp( light * fog * ( ceiling ? 0.45 : 1.0 ), 0.0, 1.0 );
                                const Uint8 c8 = static_cast<Uint8>( sh * 255.0 );
                                v.color = SDL_Color{ c8, c8, c8, 255 };
                                v.tex_coord.x = static_cast<float>( pv.u );
                                v.tex_coord.y = static_cast<float>( pv.v );
                                verts.push_back( v );
                            }
                            for( size_t k = 1; k + 1 < clipped.size(); k++ ) {
                                indices.push_back( base );
                                indices.push_back( base + static_cast<int>( k ) );
                                indices.push_back( base + static_cast<int>( k ) + 1 );
                            }
                        }
                    }
                    if( !verts.empty() ) {
                        tex->render_geometry( renderer, verts, indices );
                    }
                }
            }
        }
    }

    // Texturas de pared del tileset. Se buscan una vez por tipo de pared y cuadro
    // (nullptr = ese tipo no tiene sprite y se pinta de color sólido).
    std::unordered_map<int, const texture *> wall_tex_cache;
    std::unordered_map<std::string, const texture *> memory_tex_cache;
    std::unordered_map<std::string, veh_wall_texture> veh_tex_cache;
    const auto seen_wall_texture = [&]( const tripoint_bub_ms &p, int &tex_rot, bool &backing,
    SDL_Color & backing_color ) -> const texture * {
        tex_rot = 0;
        backing = false;
        if( here.has_furn( p ) ) {
            const furn_id f = here.furn( p );
            if( !f->transparent ) {
                const int key = ( 1 << 24 ) + f.to_i();
                auto it = wall_tex_cache.find( key );
                if( it == wall_tex_cache.end() ) {
                    it = wall_tex_cache.emplace( key, tiles.get_fp_wall_texture( f->id.str(),
                                                 TILE_CATEGORY::FURNITURE ) ).first;
                }
                return it->second;
            }
        }
        const ter_id t = here.ter( p );
        if( t->transparent ) {
            // Lo opaco que no es mueble ni terreno: partes de vehículo (puertas, paneles...)
            const vehicle *pv = nullptr;
            std::string vid;
            std::string vvar;
            int vrot = 0;
            SDL_Color vcolor{ 110, 120, 140, 255 };
            if( !vehicle_part_sprite( ch, here, p, pv, vid, vvar, vrot, vcolor ) ) {
                return nullptr;
            }
            const std::string key = vid + "|" + vvar + "|" + std::to_string( vrot );
            auto vit = veh_tex_cache.find( key );
            if( vit == veh_tex_cache.end() ) {
                veh_wall_texture vw;
                vw.tex = tiles.get_fp_wall_texture( vid, TILE_CATEGORY::VEHICLE_PART, vvar, vrot,
                                                    &vw.rotation );
                vw.color = vcolor;
                vit = veh_tex_cache.emplace( key, vw ).first;
            }
            tex_rot = vit->second.rotation;
            // Las esquinas transparentes de los sprites dejaban huecos: se rellenan con el
            // color de la pieza
            backing = vit->second.tex != nullptr;
            backing_color = vit->second.color;
            return vit->second.tex;
        }
        auto it = wall_tex_cache.find( t.to_i() );
        if( it == wall_tex_cache.end() ) {
            it = wall_tex_cache.emplace( t.to_i(), tiles.get_fp_wall_texture( t->id.str(),
                                         TILE_CATEGORY::TERRAIN ) ).first;
        }
        return it->second;
    };
    const auto memory_wall_texture = [&]( const std::string &id, TILE_CATEGORY category ) {
        auto it = memory_tex_cache.find( id );
        if( it == memory_tex_cache.end() ) {
            it = memory_tex_cache.emplace( id, tiles.get_fp_wall_texture( id, category ) ).first;
        }
        return it->second;
    };

    // Vehículo en el que está la cámara (el propio, al conducir): sus piezas no se dibujan como
    // paredes ni como bloques, para no taparse la vista; solo se ven sus parabrisas y ventanas.
    const vehicle *own_veh = nullptr;
    {
        std::string unused_id;
        std::string unused_variant;
        int unused_rot = 0;
        SDL_Color unused_color{ 0, 0, 0, 255 };
        vehicle_part_sprite( ch, here, pos, own_veh, unused_id, unused_variant, unused_rot,
                             unused_color );
    }
    std::unordered_map<std::string, glass_style> veh_glass_cache;
    // Casillas "de cristal": ventanas, puertas abiertas y rejas o vallas
    std::unordered_map<int, glass_style> glass_cache;
    const auto glass_style_for = [&]( const tripoint_bub_ms &p ) -> const glass_style & {
        const ter_id t = here.ter( p );
        auto it = glass_cache.find( t.to_i() );
        if( it == glass_cache.end() ) {
            glass_style gs;
            if( t->transparent ) {
                const bool window = t->has_flag( ter_furn_flag::TFLAG_WINDOW );
                const bool door = t->has_flag( ter_furn_flag::TFLAG_DOOR );
                const bool thin = t->has_flag( ter_furn_flag::TFLAG_THIN_OBSTACLE );
                const bool wall = t->has_flag( ter_furn_flag::TFLAG_WALL );
                const bool climbable = t->has_flag( ter_furn_flag::TFLAG_CLIMBABLE );
                // Transparente pero que no se puede atravesar: puertas dañadas, surtidores,
                // máquinas, mallas... (los suelos y el agua sí se pueden pisar)
                const bool solid_object = t->movecost == 0 && !t->has_flag( ter_furn_flag::TFLAG_FLAT );
                if( window || door || thin || solid_object ) {
                    const std::string tid = t->id.str();
                    gs.tex = tiles.get_fp_wall_texture( tid, TILE_CATEGORY::TERRAIN );
                    if( window || door || wall ) {
                        gs.height = 1.0;
                    } else if( thin || climbable ) {
                        gs.height = 0.5; // vallas y barandillas
                    } else if( tid.find( "door" ) != std::string::npos ) {
                        gs.height = 1.0; // puerta dañada
                    } else {
                        gs.height = 0.8; // máquinas, surtidores...
                    }
                    // El vidrio y las puertas abiertas se ven semitransparentes; la puerta
                    // dañada deja ver un poco a través
                    if( window ) {
                        gs.alpha = 150;
                    } else if( door ) {
                        gs.alpha = 130;
                    } else if( tid.find( "door" ) != std::string::npos ) {
                        gs.alpha = 190;
                    } else {
                        gs.alpha = 255;
                    }
                }
            }
            it = glass_cache.emplace( t.to_i(), gs ).first;
        }
        return it->second;
    };
    // Punto de la cara de una casilla donde pegó el rayo (0 a 1), para la textura
    const auto texture_u = [&]( double hit_dist, int hit_side, double rx, double ry ) {
        double wall_x = hit_side == 0 ? pos_y + hit_dist * ry : pos_x + hit_dist * rx;
        wall_x -= std::floor( wall_x );
        if( ( hit_side == 0 && rx > 0 ) || ( hit_side == 1 && ry < 0 ) ) {
            wall_x = 1.0 - wall_x; // para que la textura no salga volteada
        }
        return wall_x;
    };
    // Pieza de vehículo en la casilla `p` dibujada como lámina fija en la cara de la casilla
    // (como un sprite de pared: no gira hacia la cámara y cubre todo el ancho de la casilla):
    // los parabrisas y ventanas, semitransparentes; el resto de las piezas que dejan ver (ruedas,
    // asientos, marcos...) solo en vehículos ajenos. nullptr si no hay nada que dibujar.
    const auto vehicle_glass_style = [&]( const tripoint_bub_ms &p, bool opaque_part ) -> const glass_style * {
        const vehicle *pv = nullptr;
        std::string vid;
        std::string vvar;
        int vrot = 0;
        SDL_Color vcolor{ 0, 0, 0, 255 };
        if( !vehicle_part_sprite( ch, here, p, pv, vid, vvar, vrot, vcolor ) ) {
            return nullptr;
        }
        const bool own = pv == own_veh;
        const auto has = [&vid]( const char *word ) {
            return vid.find( word ) != std::string::npos;
        };
        const bool window = has( "windshield" ) || has( "window" );
        if( ( opaque_part && !own ) || ( own && !window ) ) {
            return nullptr; // las paredes de otros vehículos las dibuja el rayo; las piezas propias no
        }
        const std::string key = vid + "|" + vvar + "|" + std::to_string( vrot );
        auto it = veh_glass_cache.find( key );
        if( it == veh_glass_cache.end() ) {
            glass_style gs;
            gs.tex = tiles.get_fp_wall_texture( vid, TILE_CATEGORY::VEHICLE_PART, vvar, vrot, &gs.rot );
            if( window ) {
                gs.height = 0.8;
                gs.alpha = 150;
            } else if( has( "wheel" ) || has( "tire" ) ) {
                gs.height = 0.35;
            } else if( has( "seat" ) || has( "bed" ) ) {
                gs.height = 0.4;
            } else if( has( "frame" ) ) {
                gs.height = 0.2;
            } else {
                gs.height = 0.5;
            }
            it = veh_glass_cache.emplace( key, gs ).first;
        }
        return it->second.tex != nullptr ? &it->second : nullptr;
    };
    std::vector<glass_hit> glass; // por columna, de cerca a lejos
    // Dibuja las láminas de la columna, de lejos a cerca, encima de lo ya dibujado
    const auto draw_glass = [&]( int sx, int w ) {
        for( auto it = glass.rbegin(); it != glass.rend(); ++it ) {
            const double d = std::max( it->dist, 0.05 );
            const double line_h = area.h / d;
            const int height = static_cast<int>( line_h * it->style->height );
            if( height < 1 ) {
                continue;
            }
            const int tex_h = std::min( height, area.h * 8 );
            const int bottom = horizon + static_cast<int>( line_h / 2 );
            const SDL_Rect dst{ area.x + sx, bottom - tex_h, w, tex_h };
            const double shade = ( it->side == 1 ? 0.78 : 1.0 ) * std::max( 0.18, 1.0 / ( 1.0 + d * 0.12 ) ) * it->light;
            it->style->tex->render_copy_strip( renderer, &dst, it->u, 1,
                                               static_cast<Uint8>( std::clamp( shade * 255.0, 0.0, 255.0 ) ),
                                               it->style->alpha, it->style->rot );
        }
    };

    // Distancia de la pared en cada columna: sirve para tapar sprites que quedan detrás
    const int num_cols = ( area.w + col_w - 1 ) / col_w;
    std::vector<double> zbuf( num_cols, 1e30 );

    point prev_cell( -1, -1 );
    int prev_side = -1;

    for( int sx = 0; sx < area.w; sx += col_w ) {
        const int w = std::min( col_w, area.w - sx );
        const double camera_x = 2.0 * ( sx + w * 0.5 ) / area.w - 1.0;
        const double ray_x = dir_x + plane_x * camera_x;
        const double ray_y = dir_y + plane_y * camera_x;

        int map_x = pos.x();
        int map_y = pos.y();
        const double delta_x = ray_x == 0.0 ? 1e30 : std::abs( 1.0 / ray_x );
        const double delta_y = ray_y == 0.0 ? 1e30 : std::abs( 1.0 / ray_y );
        int step_x = 0;
        int step_y = 0;
        double side_x = 0.0;
        double side_y = 0.0;
        if( ray_x < 0 ) {
            step_x = -1;
            side_x = ( pos_x - map_x ) * delta_x;
        } else {
            step_x = 1;
            side_x = ( map_x + 1.0 - pos_x ) * delta_x;
        }
        if( ray_y < 0 ) {
            step_y = -1;
            side_y = ( pos_y - map_y ) * delta_y;
        } else {
            step_y = 1;
            side_y = ( map_y + 1.0 - pos_y ) * delta_y;
        }

        ray_hit hit;
        glass.clear();
        for( int i = 0; i < max_steps; i++ ) {
            int side = 0;
            if( side_x < side_y ) {
                side_x += delta_x;
                map_x += step_x;
                side = 0;
            } else {
                side_y += delta_y;
                map_y += step_y;
                side = 1;
            }
            if( map_x < 0 || map_y < 0 || map_x >= MAPSIZE_X || map_y >= MAPSIZE_Y ) {
                break;
            }
            const double dist = side == 0 ? side_x - delta_x : side_y - delta_y;
            if( dist > max_dist ) {
                break;
            }

            const lit_level ll = ch.visibility_cache[map_x][map_y];
            if( is_seen( ll ) ) {
                // La casilla se ve ahora: ¿bloquea la visión? (sin contar
                // humo/campos, que no son paredes)
                const tripoint_bub_ms p( map_x, map_y, z );
                bool opaque = !ch.transparent_cache_wo_fields[map_x][map_y];
                const glass_style *vehicle_style = nullptr;
                if( ch.get_veh_in_active_range() && ch.get_veh_exists_at( p ) ) {
                    const bool furn_opaque = here.has_furn( p ) && !here.furn( p )->transparent;
                    if( !furn_opaque && here.ter( p )->transparent ) {
                        // Parte de vehículo: las piezas del propio vehículo no son paredes
                        vehicle_style = vehicle_glass_style( p, opaque );
                        if( opaque && own_veh != nullptr ) {
                            const vehicle *pv = nullptr;
                            std::string vid;
                            std::string vvar;
                            int vrot = 0;
                            SDL_Color vcolor{ 0, 0, 0, 255 };
                            if( vehicle_part_sprite( ch, here, p, pv, vid, vvar, vrot, vcolor ) &&
                                pv == own_veh ) {
                                opaque = false;
                            }
                        }
                    }
                }
                if( opaque ) {
                    SDL_Color c = seen_wall_color( here, p );
                    if( ll == lit_level::LOW ) {
                        // Poca luz: se ve en monocromo, como en la vista 2D
                        c = to_gray( c );
                    }
                    hit.kind = hit_kind::seen;
                    hit.color = c;
                    hit.tex = seen_wall_texture( p, hit.tex_rot, hit.backing, hit.backing_color );
                    hit.dim = ll == lit_level::LOW;
                    hit.light = light_at( map_x, map_y );
                    hit.dist = dist;
                    hit.side = side;
                    hit.cell = point( map_x, map_y );
                    break;
                } else {
                    // Se ve a través de la casilla: ¿es una ventana, reja o puerta abierta, o una
                    // pieza de vehículo que se dibuja como lámina?
                    const glass_style *gs = vehicle_style;
                    if( gs == nullptr ) {
                        const glass_style &terrain_style = glass_style_for( p );
                        gs = terrain_style.tex != nullptr ? &terrain_style : nullptr;
                    }
                    if( gs != nullptr ) {
                        glass_hit g;
                        g.dist = dist;
                        g.side = side;
                        g.u = texture_u( dist, side, ray_x, ray_y );
                        g.light = light_at( map_x, map_y );
                        g.style = gs;
                        glass.push_back( g );
                    }
                }
            } else {
                // No se ve: solo se dibuja si el jugador la recuerda como pared.
                // Si no la conoce, el rayo sigue (no revelamos nada nuevo).
                const tripoint_abs_ms abs_p = here.get_abs( tripoint_bub_ms( map_x, map_y, z ) );
                std::string mem_id;
                TILE_CATEGORY mem_category = TILE_CATEGORY::NONE;
                if( remembered_wall( you, abs_p, mem_id, mem_category ) ) {
                    hit.kind = hit_kind::memory;
                    hit.color = SDL_Color{ 70, 72, 85, 255 };
                    hit.tex = memory_wall_texture( mem_id, mem_category );
                    hit.dist = dist;
                    hit.side = side;
                    hit.cell = point( map_x, map_y );
                    break;
                }
            }
        }

        if( hit.kind == hit_kind::none ) {
            prev_cell = point( -1, -1 );
            prev_side = -1;
            draw_glass( sx, w );
            continue;
        }

        const double dist = std::max( hit.dist, 0.05 );
        zbuf[sx / col_w] = dist;

        if( hit.tex != nullptr ) {
            // Punto exacto de la cara de la pared donde pegó el rayo (0 a 1)
            hit.u = texture_u( hit.dist, hit.side, ray_x, ray_y );
        }
        // Sombreado: cara norte/sur algo más oscura y atenuación por distancia
        double shade = hit.side == 1 ? 0.78 : 1.0;
        shade *= std::max( 0.18, 1.0 / ( 1.0 + dist * 0.12 ) );
        shade *= hit.light;
        if( hit.kind == hit_kind::memory ) {
            shade *= 0.8;
        }
        // Borde oscuro donde empieza otra casilla o cara: marca los bloques
        const bool edge = hit.cell != prev_cell || hit.side != prev_side;
        if( edge && sx > 0 ) {
            shade *= 0.55;
        }
        prev_cell = hit.cell;
        prev_side = hit.side;

        const int line_h = static_cast<int>( area.h / dist );
        const int top = std::max( area.y, horizon - line_h / 2 );
        const int bottom = std::min( area.y + area.h, horizon + line_h / 2 );
        if( bottom > top ) {
            if( hit.tex != nullptr ) {
                // Pared texturizada: una franja del sprite estirada a la altura de la pared.
                // El rectángulo no se recorta (lo hace el área de dibujo) para que la
                // textura no se deforme cuando la pared es más alta que la pantalla.
                const int tex_h = std::min( line_h, area.h * 8 );
                const SDL_Rect dst{ area.x + sx, horizon - tex_h / 2, w, tex_h };
                const double tex_shade = shade;
                if( hit.backing ) {
                    // Fondo del color de la pieza: tapa los huecos de las esquinas transparentes
                    geometry->rect( renderer, SDL_Rect{ area.x + sx, top, w, bottom - top },
                                    scale_color( hit.backing_color, shade ) );
                }
                hit.tex->render_copy_strip( renderer, &dst, hit.u, 1,
                                            static_cast<Uint8>( std::clamp( tex_shade * 255.0, 0.0, 255.0 ) ),
                                            255, hit.tex_rot );
            } else {
                geometry->rect( renderer, SDL_Rect{ area.x + sx, top, w, bottom - top },
                                scale_color( hit.color, shade ) );
            }
        }
        draw_glass( sx, w );
    }

    // Franjas de pantalla donde algo a distancia `depth` no queda tapado por una pared
    // más cercana. `half_span` es el medio ancho (en píxeles) que se revisa alrededor de center_x.
    const auto visible_clips = [&]( int center_x, int half_span, double depth ) {
        std::vector<SDL_Rect> clips;
        if( center_x + half_span < area.x || center_x - half_span > area.x + area.w ) {
            return clips;
        }
        const int first_col = std::max( 0, ( center_x - half_span - area.x ) / col_w );
        const int last_col = std::min( num_cols - 1, ( center_x + half_span - area.x ) / col_w );
        int run_start = -1;
        for( int c = first_col; c <= last_col + 1; c++ ) {
            const bool visible = c <= last_col && depth < zbuf[c] + 0.01;
            if( visible && run_start < 0 ) {
                run_start = c;
            } else if( !visible && run_start >= 0 ) {
                const int x0 = area.x + run_start * col_w;
                const int x1 = std::min( area.x + area.w, area.x + c * col_w );
                clips.push_back( SDL_Rect{ x0, area.y, x1 - x0, area.h } );
                run_start = -1;
            }
        }
        return clips;
    };

    // Posición de una casilla respecto de la cámara:
    // depth = distancia en la dirección de la mirada, lateral = desvío a la derecha.
    const double cam_det = dir_x * plane_y - plane_x * dir_y;
    const auto project = [&]( const tripoint_bub_ms &p, double &depth, double &lateral ) {
        const double dx = p.x() - pos.x();
        const double dy = p.y() - pos.y();
        depth = ( dx * plane_y - plane_x * dy ) / cam_det;
        lateral = ( dir_x * dy - dir_y * dx ) / cam_det;
    };

    // Dibuja un rectángulo recortado a una franja
    const auto fill_clipped = [&]( const SDL_Rect &r, const SDL_Rect &clip, const SDL_Color &c ) {
        const int x0 = std::max( r.x, clip.x );
        const int y0 = std::max( r.y, clip.y );
        const int x1 = std::min( r.x + r.w, clip.x + clip.w );
        const int y1 = std::min( r.y + r.h, clip.y + clip.h );
        if( x1 > x0 && y1 > y0 ) {
            geometry->rect( renderer, SDL_Rect{ x0, y0, x1 - x0, y1 - y0 }, c );
        }
    };

    // ---- Sprites: monstruos, NPC y objetos del suelo (billboards) ----
    {
        struct billboard {
            std::string id;
            std::string variant;    // variante del sprite (partes de vehículo)
            const Character *character = nullptr; // para dibujar su ropa y equipo encima
            TILE_CATEGORY category = TILE_CATEGORY::NONE;
            double depth = 0.0;     // distancia en la dirección de la mirada
            double cam = 0.0;       // posición horizontal en pantalla: -1 (izq.) a 1 (der.)
            double height_scale = 1.0; // 1.0 = alto de una pared
            lit_level ll = lit_level::LIT;
            double light = 1.0;     // iluminación de la casilla
        };
        std::vector<billboard> boards;
        const int range = std::min( quality.sprite_range, draw_distance );
        // Resuelve (casilla - jugador) = depth * dir + lateral * plane
        const double det = dir_x * plane_y - plane_x * dir_y;
        creature_tracker &tracker = get_creature_tracker();
        for( int dy = -range; dy <= range; dy++ ) {
            for( int dx = -range; dx <= range; dx++ ) {
                if( dx == 0 && dy == 0 ) {
                    continue;
                }
                const int cx = pos.x() + dx;
                const int cy = pos.y() + dy;
                if( cx < 0 || cy < 0 || cx >= MAPSIZE_X || cy >= MAPSIZE_Y ) {
                    continue;
                }
                const double depth = ( dx * plane_y - plane_x * dy ) / det;
                if( depth < 0.3 || depth > range ) {
                    continue;
                }
                const double lateral = ( dir_x * dy - dir_y * dx ) / det;
                const double cam = lateral / depth;
                if( std::abs( cam ) > 1.3 ) {
                    continue;
                }
                const lit_level ll = ch.visibility_cache[cx][cy];
                if( !is_seen( ll ) ) {
                    continue;
                }
                const tripoint_bub_ms p( cx, cy, z );
                // Muebles que no tapan la vista (mesas, sillas, sofás...): se dibujan con su
                // sprite; los bajos (que se pueden atravesar) la mitad de alto que los obstáculos.
                if( here.has_furn( p ) ) {
                    const furn_id f = here.furn( p );
                    if( f->transparent && !f->has_flag( ter_furn_flag::TFLAG_FLAT ) ) {
                        billboard fb;
                        fb.id = f->id.str();
                        fb.category = TILE_CATEGORY::FURNITURE;
                        fb.depth = depth;
                        fb.cam = cam;
                        fb.ll = ll;
                        fb.light = light_at( cx, cy );
                        fb.height_scale = here.impassable( p ) ? 0.75 : 0.45;
                        boards.push_back( std::move( fb ) );
                    }
                }

                billboard b;
                b.depth = depth;
                b.cam = cam;
                b.ll = ll;
                b.light = light_at( cx, cy );

                Creature *critter = tracker.creature_at( p, true );
                if( critter != nullptr && critter->is_avatar() ) {
                    // El jugador visto desde otra posición de la cámara
                    b.id = you.male ? "player_male" : "player_female";
                    b.character = critter->as_character();
                    b.category = TILE_CATEGORY::NONE;
                    b.height_scale = 0.9;
                } else if( critter != nullptr && you.sees( here, *critter ) ) {
                    if( const monster *m = critter->as_monster() ) {
                        b.id = m->type->id.str();
                        b.category = TILE_CATEGORY::MONSTER;
                        b.height_scale = 0.9;
                    } else if( const Character *c = critter->as_character() ) {
                        b.id = c->male ? "npc_male" : "npc_female";
                        b.character = c;
                        b.category = TILE_CATEGORY::NONE;
                        b.height_scale = 0.9;
                    }
                } else if( here.has_items( p ) ) {
                    map_stack stack = here.i_at( p );
                    if( !stack.empty() ) {
                        b.id = stack.begin()->typeId().str();
                        b.category = TILE_CATEGORY::ITEM;
                        b.height_scale = 0.3;
                    }
                }
                if( !b.id.empty() ) {
                    boards.push_back( std::move( b ) );
                }
            }
        }

        // De lejos a cerca (a igual distancia, primero el mueble y encima lo que hay sobre él),
        // y como mucho 120 sprites por cuadro
        std::stable_sort( boards.begin(), boards.end(), []( const billboard & a, const billboard & b ) {
            return a.depth > b.depth;
        } );
        if( boards.size() > 120 ) {
            boards.erase( boards.begin(), boards.end() - 120 );
        }

        for( const billboard &b : boards ) {
            const double line_h = area.h / b.depth;
            const int height = static_cast<int>( line_h * b.height_scale );
            if( height < 2 ) {
                continue;
            }
            const int bottom = horizon + static_cast<int>( line_h / 2 );
            const int center_x = area.x + static_cast<int>( ( b.cam + 1.0 ) * 0.5 * area.w );

            // Columnas donde el sprite no queda tapado por una pared más cercana
            const std::vector<SDL_Rect> clips = visible_clips( center_x, height, b.depth );
            if( clips.empty() ) {
                continue;
            }

            double shade = std::max( 0.3, 1.0 / ( 1.0 + b.depth * 0.12 ) );
            shade *= b.light;
            const int shade_i = static_cast<int>( 255 * shade );
            tiles.draw_fp_sprite( b.id, b.category, center_x, bottom, height, shade_i, clips,
                                  b.variant );
            if( b.character != nullptr ) {
                tiles.draw_fp_overlays( *b.character, center_x, bottom, height, shade_i, clips );
            }
        }
        // draw_fp_sprite deja el recorte de la última franja: se restaura el del área
        SDL_RenderSetClipRect( renderer.get(), &area );
    }

    // ---- Mirar y apuntar: cursor, resaltados y línea de tiro ----
    {
        const SDL_Color target_color{ 255, 70, 70, 255 };
        const SDL_Color trail_color{ 255, 200, 70, 255 };
        const SDL_Color marker_color{ 255, 230, 90, 255 };

        // Trayectoria: puntos sobre el suelo. Igual que en 2D, la línea de apuntado
        // solo se muestra si el jugador ve el punto final.
        if( overlay.line.size() > 1 &&
            ( !overlay.line_is_target || you.sees( here, overlay.line_pos ) ) ) {
            for( size_t i = 0; i + 1 < overlay.line.size(); i++ ) {
                const tripoint_bub_ms &p = overlay.line[i];
                if( p.z() != z ) {
                    continue;
                }
                double depth = 0.0;
                double lateral = 0.0;
                project( p, depth, lateral );
                if( depth < 0.3 || std::abs( lateral / depth ) > 1.2 ) {
                    continue;
                }
                const double line_h = area.h / depth;
                const int size = std::max( 3, static_cast<int>( line_h * 0.12 ) );
                const int cx = area.x + static_cast<int>( ( lateral / depth + 1.0 ) * 0.5 * area.w );
                const int fy = horizon + static_cast<int>( line_h / 2 ) - size;
                const SDL_Rect dot{ cx - size / 2, fy - size / 2, size, size };
                const SDL_Color &dot_color = overlay.line_is_target ? target_color : trail_color;
                for( const SDL_Rect &clip : visible_clips( cx, size, depth - 0.55 ) ) {
                    fill_clipped( dot, clip, dot_color );
                }
            }
        }

        // Marcadores (cursor, resaltado, punto final de la línea): se usa el sprite del
        // tileset y, si no existe, un marco simple. Si queda fuera de pantalla se marca
        // el borde del lado hacia donde hay que girar.
        const auto draw_marker = [&]( const std::string &id, const tripoint_bub_ms &p,
        const SDL_Color & color, bool edge_hint ) {
            if( p.z() != z ) {
                return;
            }
            double depth = 0.0;
            double lateral = 0.0;
            project( p, depth, lateral );
            if( depth < 0.3 || std::abs( lateral / depth ) > 1.3 ) {
                if( edge_hint && ( p.x() != pos.x() || p.y() != pos.y() ) ) {
                    const int bar_w = std::max( 6, area.w / 50 );
                    const int bar_h = area.h / 3;
                    const int bx = lateral < 0 ? area.x : area.x + area.w - bar_w;
                    geometry->rect( renderer, SDL_Rect{ bx, horizon - bar_h / 2, bar_w, bar_h }, color );
                }
                return;
            }
            const double line_h = area.h / depth;
            const int height = static_cast<int>( line_h * 0.9 );
            if( height < 4 ) {
                return;
            }
            const int bottom = horizon + static_cast<int>( line_h / 2 );
            const int cx = area.x + static_cast<int>( ( lateral / depth + 1.0 ) * 0.5 * area.w );
            const std::vector<SDL_Rect> clips = visible_clips( cx, height, depth - 0.55 );
            if( clips.empty() ) {
                return;
            }
            if( tiles.draw_fp_sprite( id, TILE_CATEGORY::NONE, cx, bottom, height, 255, clips ) ) {
                return;
            }
            const int t = std::max( 2, height / 14 );
            const int w = height;
            const int x = cx - w / 2;
            const int y = bottom - height;
            for( const SDL_Rect &clip : clips ) {
                fill_clipped( SDL_Rect{ x, y, w, t }, clip, color );
                fill_clipped( SDL_Rect{ x, y + height - t, w, t }, clip, color );
                fill_clipped( SDL_Rect{ x, y, t, height }, clip, color );
                fill_clipped( SDL_Rect{ x + w - t, y, t, height }, clip, color );
            }
        };

        for( const tripoint_bub_ms &p : overlay.highlights ) {
            draw_marker( "highlight", p, marker_color, false );
        }
        if( overlay.line.size() > 1 && !overlay.line_endpoint_id.empty() &&
            ( !overlay.line_is_target || you.sees( here, overlay.line_pos ) ) ) {
            draw_marker( overlay.line_endpoint_id, overlay.line.back(),
                         overlay.line_is_target ? target_color : trail_color, false );
        }
        for( const tripoint_bub_ms &p : overlay.cursors ) {
            draw_marker( "cursor", p, marker_color, true );
        }
        // draw_fp_sprite y los marcos dejan el recorte de la última franja
        SDL_RenderSetClipRect( renderer.get(), &area );

        // Mirar: la casilla que la cámara enfoca (la que describe el panel) se marca con un marco
        if( looking ) {
            const tripoint_bub_ms &cursor_cell = overlay.cursors.back();
            const tripoint_bub_ms info_cell = look_info_cell( cursor_cell );
            if( info_cell != cursor_cell ) {
                draw_marker( "cursor", info_cell, marker_color, false );
                SDL_RenderSetClipRect( renderer.get(), &area );
            }
        }

        // Mirar y apuntar: la cámara está sobre el cursor, así que se marca el centro de la pantalla
        if( cursor_active ) {
            const int arm = std::max( 6, area.h / 40 );
            const int th = std::max( 2, area.h / 200 );
            const int mx = area.x + area.w / 2;
            geometry->rect( renderer, SDL_Rect{ mx - arm, horizon - th / 2, arm - th, th }, marker_color );
            geometry->rect( renderer, SDL_Rect{ mx + th, horizon - th / 2, arm - th, th }, marker_color );
            geometry->rect( renderer, SDL_Rect{ mx - th / 2, horizon - arm, th, arm - th }, marker_color );
            geometry->rect( renderer, SDL_Rect{ mx - th / 2, horizon + th, th, arm - th }, marker_color );
        }
    }

    draw_compass( renderer, geometry, area, displaced );
    return true;
}

#endif // TILES

} // namespace first_person
