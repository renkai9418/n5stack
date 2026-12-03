#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum { TILE_LEFT, TILE_RIGHT, TILE_UP, TILE_DOWN } tile_direction_t;

typedef struct {
    uint8_t cells[16];
    uint32_t score, moves;
} tile_stack_t;

void tile_stack_start(tile_stack_t *game, uint32_t first, uint32_t second);
bool tile_stack_move(tile_stack_t *game, tile_direction_t direction, uint32_t position);
bool tile_stack_has_moves(const tile_stack_t *game);
bool tile_stack_has_target(const tile_stack_t *game, uint8_t level);
