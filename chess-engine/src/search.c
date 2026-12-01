#include "search.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

// wider than any score, used as the starting window
#define INF 1000000
// score for being checkmated, far above any material total
#define MATE 100000

// material score in centipawns from the side to move's view
int evaluate(const Board *board)
{
    // indexed by the Piece enum, kings are 0 since both sides always have one
    static const int VALUES[] = {0, 100, 300, 300, 500, 900, 0, -100, -300, -300, -500, -900, 0};
    int score = 0;
    for (int sq = 0; sq < 64; ++sq) score += VALUES[board->squares[sq]];
    return board->side_to_move == WHITE ? score : -score;
}

// put captures first so alpha-beta finds cutoffs sooner
static void order_moves(MoveList *list)
{
    int front = 0;
    for (int i = 0; i < list->count; ++i) {
        if (!(list->moves[i].flags & MOVE_CAPTURE)) continue;
        Move capture = list->moves[i];
        list->moves[i] = list->moves[front];
        list->moves[front++] = capture;
    }
}

// negamax with alpha-beta, same recursion as document/baseline/alphabeta.c but on real positions
// ply is the distance from the root, the root records the best move and every node bumps the count
static int negamax(const Board *board, int depth, int ply, int alpha, int beta, SearchResult *result)
{
    ++result->nodes;
    if (depth == 0) return evaluate(board);
    MoveList list;
    generate_legal_moves(board, &list);
    if (list.count == 0) return in_check(board) ? -MATE + ply : 0; // checkmate (sooner is worse), or stalemate
    order_moves(&list);
    for (int i = 0; i < list.count; ++i) {
        Board next;
        make_move(board, list.moves[i], &next);
        int score = -negamax(&next, depth - 1, ply + 1, -beta, -alpha, result);
        if (score >= beta) return beta; // cutoff, the opponent won't allow this line
        if (score > alpha) {
            alpha = score;
            if (ply == 0) {
                result->best_move = list.moves[i];
                result->has_best_move = true;
            }
        }
    }
    return alpha;
}

// single threaded search, the baseline every parallel version is compared against
SearchResult search_sequential(const Board *board, int depth)
{
    SearchResult result = {0};
    result.score = negamax(board, depth, 0, -INF, INF, &result);
    return result;
}

// one thread's dealt root moves and what it found
typedef struct {
    const Board *board;
    MoveList moves;
    int depth;
    SearchResult result;
} StaticTask;

// search this thread's root moves with a private alpha, nothing here is shared with other threads
// repeats negamax's root best-move tracking, merging them would complicate sequential's no-moves and depth 0 cases
static void *static_worker(void *arg)
{
    StaticTask *task = arg;
    int alpha = -INF;
    for (int i = 0; i < task->moves.count; ++i) {
        Move move = task->moves.moves[i];
        Board next;
        make_move(task->board, move, &next);
        int score = -negamax(&next, task->depth - 1, 1, -INF, -alpha, &task->result);
        if (score > alpha) {
            alpha = score;
            task->result.best_move = move;
            task->result.has_best_move = true;
        }
    }
    task->result.score = alpha;
    return NULL;
}

// print what failed and stop, a thread that can't start or finish leaves no valid result
static void die(const char *message)
{
    fputs(message, stderr);
    abort();
}

// static root split, root moves are dealt round-robin to threads and the best result wins after the join
// on a tie the lowest numbered thread wins, so the best move can differ from sequential but the score can't
SearchResult search_static(const Board *board, int depth, int threads)
{
    MoveList moves;
    generate_legal_moves(board, &moves);
    if (depth < 1 || moves.count == 0) return search_sequential(board, depth); // nothing to split
    order_moves(&moves);

    StaticTask tasks[MAX_THREADS];
    for (int t = 0; t < threads; ++t) tasks[t] = (StaticTask){.board = board, .depth = depth};
    for (int i = 0; i < moves.count; ++i) { // move i goes to thread i % threads
        MoveList *hand = &tasks[i % threads].moves;
        hand->moves[hand->count++] = moves.moves[i];
    }

    pthread_t ids[MAX_THREADS];
    for (int t = 0; t < threads; ++t)
        if (pthread_create(&ids[t], NULL, static_worker, &tasks[t]) != 0) die("search_static: pthread_create failed\n");
    SearchResult result = {.score = -INF, .nodes = 1}; // the root itself counts as a node
    for (int t = 0; t < threads; ++t) {
        if (pthread_join(ids[t], NULL) != 0) die("search_static: pthread_join failed\n");
        result.nodes += tasks[t].result.nodes;
        if (tasks[t].result.score > result.score) { // a thread dealt no moves keeps -INF and never wins
            result.score = tasks[t].result.score;
            result.best_move = tasks[t].result.best_move;
            result.has_best_move = true;
        }
    }
    return result;
}

typedef enum {
    DYNAMIC_UNASSIGNED,
    DYNAMIC_ASSIGNED,
    DYNAMIC_COMPLETED
} DynamicTaskStatus;

typedef struct {
    Move move;
    DynamicTaskStatus status;
    SearchResult result;
} DynamicTask;

typedef struct {
    const Board *board;
    int depth;
    DynamicTask *tasks;
    int task_count;
    pthread_mutex_t task_lock;
    SearchResult result;
    pthread_mutex_t result_lock;
} DynamicSearchState;

// Abstraction for task selection. Thread-safe selection of available tasks.
// Currently traverses the task list until the FIRST available task is found. This is a simple implementation, but it can be improved in the future.
static DynamicTask *dynamic_choose_task(DynamicSearchState *state)
{
    pthread_mutex_lock(&state->task_lock);
    for (int i = 0; i < state->task_count; ++i) {
        if (state->tasks[i].status == DYNAMIC_UNASSIGNED) {
            state->tasks[i].status = DYNAMIC_ASSIGNED;
            pthread_mutex_unlock(&state->task_lock);
            return &state->tasks[i];
        }
    }
    pthread_mutex_unlock(&state->task_lock);
    return NULL;
}

// Main working loop for each thread in the dynamic search.
static void *dynamic_worker(void *arg)
{
    // receive initial root state
    DynamicSearchState *state = arg;
    for (;;) {
        // Choose a task to work on. Exit loop on no tasks remaining.
        DynamicTask *task = dynamic_choose_task(state);
        if (task == NULL) return NULL;

        SearchResult result = {0};
        Board next;
        make_move(state->board, task->move, &next);

        pthread_mutex_lock(&state->result_lock);
        int alpha = state->result.score;
        pthread_mutex_unlock(&state->result_lock);

        // Each thread performs a negamax search on the assigned task, using the current best score as alpha.
        result.score = -negamax(&next, state->depth - 1, 1, -INF, -alpha, &result);
        result.best_move = task->move;
        result.has_best_move = true;

        // Update global best result state if this thread's result is better than the current best.
        pthread_mutex_lock(&state->result_lock);
        if (result.score > state->result.score) {
            state->result.score = result.score;
            state->result.best_move = task->move;
            state->result.has_best_move = true;
        }
        pthread_mutex_unlock(&state->result_lock);

        // Global update to tasks state.
        pthread_mutex_lock(&state->task_lock);
        task->result = result;
        state->tasks[task - state->tasks].status = DYNAMIC_COMPLETED;
        pthread_mutex_unlock(&state->task_lock);
    }
}

// Dynamic Root Split: Root moves are assigned dynamically to threads.
// Each thread picks up a new task as soon as it finishes its current one.
// The best result is determined after all threads have completed their tasks.
SearchResult search_dynamic(const Board *board, int depth, int threads)
{
    MoveList moves;
    generate_legal_moves(board, &moves);
    if (depth < 1 || moves.count == 0) return search_sequential(board, depth);
    if (threads < 1) threads = 1;
    if (threads > MAX_THREADS) threads = MAX_THREADS;
    order_moves(&moves);

    // Set initial Root State for the dynamic search.
    DynamicSearchState state = {
        .board = board,             // Copy of board state for subtree.
        .depth = depth,             // Current depth of search.
        .task_count = moves.count,  // Tasks corresponds to branching moves from root.
        .result = {.score = -INF, .nodes = 1, .has_best_move = false},
    };

    // Assign Initial Tasks from the Root Move.
    state.tasks = calloc((size_t)moves.count, sizeof(*state.tasks));
    if (state.tasks == NULL) die("search_dynamic: calloc failed\n");
    for (int i = 0; i < moves.count; ++i) {
        state.tasks[i].move = moves.moves[i];
        state.tasks[i].status = DYNAMIC_UNASSIGNED;
    }

    // Initialize locks for task and result assignment.
    // These locks are used to ensure thread safety when accessing shared state.
    if (pthread_mutex_init(&state.task_lock, NULL) != 0 ||
        pthread_mutex_init(&state.result_lock, NULL) != 0) {
        die("search_dynamic: pthread_mutex_init failed\n");
    }

    // Initialize threads as workers and begin dynamic search.
    pthread_t ids[MAX_THREADS];
    for (int t = 0; t < threads; ++t) {
        if (pthread_create(&ids[t], NULL, dynamic_worker, &state) != 0) {
            die("search_dynamic: pthread_create failed\n");
        }
    }
    // Wait for all threads to finish their work.
    for (int t = 0; t < threads; ++t) {
        if (pthread_join(ids[t], NULL) != 0) {
            die("search_dynamic: pthread_join failed\n");
        }
    }
    // Get best move.
    for (int i = 0; i < moves.count; ++i) {
        state.result.nodes += state.tasks[i].result.nodes;
    }

    pthread_mutex_destroy(&state.task_lock);
    pthread_mutex_destroy(&state.result_lock);
    free(state.tasks);
    return state.result;
}