#ifndef SEARCH_H
#define SEARCH_H

#include <stdbool.h>
#include "movegen.h"
#include <pthread.h>

/*
best_move:     move selected by the search algorithm.
score:         evaluation relative to the side to move at the root, value in centipawns
                    positive means favorable for the side to move at the root. 
                    negamax evals must consistently follow the side-to-move perspective at each node
nodes:         total number of search nodes visited.
                    depth is measured in plies (half-moves)
has_best_move: indicates whether best_move contains a valid move.

a search may produce an evaluation without returning a move,
such as when the current position is checkmate or stalemate.

the node count will be used for metrics
*/
typedef struct {
    Move best_move;
    int score;
    uint64_t nodes;
    bool has_best_move;
} SearchResult;

// States for tasks assigend in dynamic root split search.
typedef enum {
    DYNAMIC_UNASSIGNED, // Initial state
    DYNAMIC_ASSIGNED,   // Worker assigned
    DYNAMIC_COMPLETED   // Search completed
} DynamicTaskStatus;

// Each task in dynamic root split corresponds to a move branch from the root subtree position.
typedef struct {
    Move move;                  // Branch from root
    DynamicTaskStatus status;   // Current state of the task
    SearchResult result;        // Evaluation result of the task after search completion
} DynamicTask;

// Search state for dynamic root split, shared among threads.
typedef struct {
    const Board *board;             // Copy of board state for subtree.
    int depth;                      // Current depth of search.
    DynamicTask *tasks;             // Array of tasks corresponding to root moves.
    int task_count;                 // Total number of tasks (root moves) to be processed.
    pthread_mutex_t task_lock;      // Lock for synchronizing access to tasks.
    SearchResult result;            // Global best result across all threads.
    pthread_mutex_t result_lock;    // Lock for synchronizing access to the global best result.
} DynamicSearchState;

/*
searches a chess position using a single thread.

board: Starting position, treated as read-only.
depth: Maximum search depth measured in plies (halfmoves).

returns a SearchResult containing the selected move,
evaluation score, and number of nodes searched.
*/
SearchResult search_sequential(const Board *board, int depth);

//most threads any parallel search will start
#define MAX_THREADS 64

//static root split, root moves dealt round-robin to threads (1 to MAX_THREADS) that each keep a private alpha
SearchResult search_static(const Board *board, int depth, int threads);

//dynamic root split, threads pull root moves from a shared queue and share a root alpha
SearchResult search_dynamic(const Board *board, int depth, int threads);

//material score in centipawns from the side to move's view
int evaluate(const Board *board);

#endif
