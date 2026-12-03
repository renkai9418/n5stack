#include "tile_stack.h"
#include <string.h>

#define MAX_LEVEL 15

static void drop_tile(tile_stack_t *game, uint32_t position, uint8_t level)
{
    unsigned empty[16], count = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (!game->cells[i]) empty[count++] = i;
    }
    if (count) game->cells[empty[position % count]] = level;
}

void tile_stack_start(tile_stack_t *game, uint32_t first, uint32_t second)
{
    *game = (tile_stack_t){0};
    drop_tile(game, first, 1);
    drop_tile(game, second, 1);
}

static unsigned cell_index(tile_direction_t direction, unsigned line, unsigned step)
{
    switch (direction) {
        case TILE_RIGHT: return line * 4 + 3 - step;
        case TILE_UP: return step * 4 + line;
        case TILE_DOWN: return (3 - step) * 4 + line;
        default: return line * 4 + step;
    }
}

bool tile_stack_move(tile_stack_t *game, tile_direction_t direction, uint32_t position)
{
    tile_stack_t next = *game;
    for (unsigned line = 0; line < 4; ++line) {
        uint8_t values[4], merged[4] = {0};
        unsigned count = 0, written = 0;
        for (unsigned step = 0; step < 4; ++step) {
            const uint8_t value = game->cells[cell_index(direction, line, step)];
            if (value) values[count++] = value;
        }
        for (unsigned i = 0; i < count; ++i) {
            uint8_t value = values[i];
            if (i + 1 < count && values[i + 1] == value && value < MAX_LEVEL) {
                ++value;
                ++i;
                next.score += 1U << value;
            }
            merged[written++] = value;
        }
        for (unsigned step = 0; step < 4; ++step) {
            next.cells[cell_index(direction, line, step)] = merged[step];
        }
    }
    if (!memcmp(game->cells, next.cells, sizeof(next.cells))) return false;
    ++next.moves;
    drop_tile(&next, position, next.moves % 4 == 0 ? 2 : 1);
    *game = next;
    return true;
}

bool tile_stack_has_moves(const tile_stack_t *game)
{
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t value = game->cells[i];
        if (!value || (value < MAX_LEVEL && ((i % 4 < 3 && value == game->cells[i + 1]) ||
            (i < 12 && value == game->cells[i + 4])))) return true;
    }
    return false;
}

bool tile_stack_has_target(const tile_stack_t *game, uint8_t level)
{
    for (unsigned i = 0; i < 16; ++i) {
        if (game->cells[i] >= level) return true;
    }
    return false;
}
