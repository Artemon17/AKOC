#define _POSIX_C_SOURCE 200809L

#include "config.h"
#include "map.h"
#include "world.h"
#include "render.h"
#include "sim.h"
#include "term.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *config_path;
    const char *map_path;
    unsigned seed;
    long delay_ms;
    int show_frames;
    int use_ansi;
    int scan_stations;

    const char *listen_ip;
    int listen_port;

    int st_r;
    int st_c;
    int st_given;
} Options;

static void usage(const char *prog) {
    fprintf(stderr,
        "Использование: %s [опции]\n"
        "  --conditions FILE    файл конфига\n"
        "  --map FILE           файл карты\n"
        "  --station R C        поставить станцию в (R,C)\n"
        "  --station-scan       перебрать всех кандидатов из карты\n"
        "  --seed N             seed ГПСЧ\n"
        "  --delay MS           задержка между тактами\n"
        "  --quiet              не рисовать кадры\n"
        "  --no-ansi            отключить ANSI\n"
        "  --listen IP PORT     запустить TCP-сервер\n",
        prog);
}

static int parse_args(int argc, char **argv, Options *o) {
    o->config_path = "data/conditions.conf";
    o->map_path = NULL;
    o->seed = (unsigned)time(NULL);
    o->delay_ms = 300;
    o->show_frames = 1;
    o->use_ansi = 1;
    o->scan_stations = 0;
    o->st_given = 0;
    o->listen_ip = NULL;
    o->listen_port = 0;
    o->st_r = 0;
    o->st_c = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--conditions") && i + 1 < argc) {
            o->config_path = argv[++i];
        } else if (!strcmp(argv[i], "--map") && i + 1 < argc) {
            o->map_path = argv[++i];
        } else if (!strcmp(argv[i], "--station") && i + 2 < argc) {
            o->st_r = atoi(argv[++i]);
            o->st_c = atoi(argv[++i]);
            o->st_given = 1;
        } else if (!strcmp(argv[i], "--station-scan")) {
            o->scan_stations = 1;
        } else if (!strcmp(argv[i], "--seed") && i + 1 < argc) {
            o->seed = (unsigned)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--delay") && i + 1 < argc) {
            o->delay_ms = strtol(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--quiet")) {
            o->show_frames = 0;
        } else if (!strcmp(argv[i], "--no-ansi")) {
            o->use_ansi = 0;
        } else if (!strcmp(argv[i], "--listen") && i + 2 < argc) {
            o->listen_ip = argv[++i];
            o->listen_port = atoi(argv[++i]);

            if (o->listen_port < 1 || o->listen_port > 65535) {
                fprintf(stderr, "Неверный порт TCP\n");
                return -1;
            }
        } else {
            fprintf(stderr, "Неизвестный аргумент: %s\n", argv[i]);
            usage(argv[0]);
            return -1;
        }
    }

    return 0;
}

static long long monotonic_ms(void) {
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return -1;

    return (long long)ts.tv_sec * 1000LL +
           (long long)ts.tv_nsec / 1000000LL;
}

static int wait_with_network(const Options *o, int watch_keyboard) {
    if (o->delay_ms <= 0) {
        if (o->listen_ip)
            net_server_wait(0);

        if (o->listen_ip && net_shutdown_requested())
            return 1;

        if (watch_keyboard && o->use_ansi && term_poll_key() == 'q')
            return 2;

        if (term_should_stop())
            return 2;

        return 0;
    }

    long long start = monotonic_ms();

    if (start < 0)
        return 2;

    long long deadline = start + (long long)o->delay_ms;

    for (;;) {
        long long now = monotonic_ms();

        if (now < 0)
            return 2;

        long long remaining = deadline - now;

        if (remaining <= 0)
            break;

        int timeout = remaining > 50 ? 50 : (int)remaining;

        if (o->listen_ip)
            net_server_wait(timeout);
        else
            term_sleep_ms(timeout);

        if (o->listen_ip && net_shutdown_requested())
            return 1;

        if (watch_keyboard && o->use_ansi &&
            term_poll_key() == 'q') {
            return 2;
        }

        if (term_should_stop())
            return 2;
    }

    return 0;
}

static void prepare_network(World *w, const Options *o) {
    if (!o->listen_ip)
        return;

    net_server_wait(0);
    net_server_wait(0);

    net_publish_state(w);

    net_server_wait(0);
}

static SimResult run_interactive(World *w, const Options *o) {
    term_install_signals();

    if (o->use_ansi) {
        if (term_raw_mode() != 0)
            return RESULT_INTERRUPTED;

        term_hide_cursor();
    }

    prepare_network(w, o);

    render_frame(w);

    int wait_result = wait_with_network(o, 1);

    SimResult r = wait_result != 0
        ? RESULT_INTERRUPTED
        : sim_finished(w);

    while (r == RESULT_RUNNING) {
        if (o->use_ansi && term_poll_key() == 'q') {
            r = RESULT_INTERRUPTED;
            break;
        }

        if (term_should_stop() ||
            (o->listen_ip && net_shutdown_requested())) {
            r = RESULT_INTERRUPTED;
            break;
        }

        sim_tick(w);

        render_frame(w);

        wait_result = wait_with_network(o, 1);

        if (wait_result != 0) {
            r = RESULT_INTERRUPTED;
            break;
        }

        r = sim_finished(w);
    }

    if (o->use_ansi) {
        term_show_cursor();
        term_reset_color();
        term_restore_mode();
    }

    return r;
}

static SimResult run_quiet(World *w, const Options *o) {
    term_install_signals();

    prepare_network(w, o);

    SimResult r = sim_finished(w);

    while (r == RESULT_RUNNING) {
        if (o->listen_ip && net_shutdown_requested())
            return RESULT_INTERRUPTED;

        sim_tick(w);

        int wait_result = wait_with_network(o, 0);

        if (wait_result != 0)
            return RESULT_INTERRUPTED;

        r = sim_finished(w);
    }

    return r;
}

static void print_result(const char *map_path,
                         const char *config_path,
                         int st_r,
                         int st_c,
                         SimResult r,
                         const World *w,
                         unsigned seed) {
    int R = w->map->rows;
    int C = w->map->cols;
    int total = R * C;

    int burning = 0;
    int burnt = 0;
    int ext = 0;
    int flammable_total = 0;
    int flammable_untouched = 0;

    for (int i = 0; i < total; i++) {
        Terrain t = w->map->cells[i];

        int flammable =
            t != TERRAIN_WATER && t != TERRAIN_FIREBREAK;

        if (flammable)
            flammable_total++;

        switch (w->state[i]) {
            case ST_BURNING:
                burning++;
                break;

            case ST_BURNT:
                burnt++;
                break;

            case ST_EXTINGUISHED:
                ext++;
                break;

            case ST_SAFE:
                if (flammable)
                    flammable_untouched++;
                break;
        }
    }

    int tasks_done = 0;
    int tasks_cancelled = 0;
    int tasks_pending = 0;
    int tasks_active = 0;

    for (int i = 0; i < w->tasks.count; i++) {
        switch (w->tasks.items[i].state) {
            case TASK_DONE:
                tasks_done++;
                break;

            case TASK_CANCELLED:
                tasks_cancelled++;
                break;

            case TASK_PENDING:
                tasks_pending++;
                break;

            case TASK_ASSIGNED:
            case TASK_IN_PROGRESS:
                tasks_active++;
                break;
        }
    }

    const char *verdict;

    switch (r) {
        case RESULT_EXTINGUISHED:
            verdict = "Пожар полностью ликвидирован";
            break;

        case RESULT_TERRITORY_EXHAUSTED:
            verdict = "Всё, что могло гореть, выгорело";
            break;

        case RESULT_TICK_LIMIT:
            verdict = "Лимит тактов исчерпан, пожар не потушен";
            break;

        case RESULT_INTERRUPTED:
            verdict = "Симуляция прервана";
            break;

        default:
            verdict = "—";
            break;
    }

    printf("────────── ИТОГ ──────────\n");
    printf("Карта:      %s\n", map_path);
    printf("Условия:    %s\n", config_path);
    printf("Станция:    (%d,%d)\n", st_r + 1, st_c + 1);
    printf("Результат:  %s — %s\n", sim_result_name(r), verdict);
    printf("Тактов:     %d\n", w->tick);
    printf("seed:       %u\n", seed);

    printf("\n── Состояние карты ──\n");
    printf("  Всего клеток:          %d\n", total);
    printf("  Из них горючих:        %d\n", flammable_total);
    printf("  Негорючих (вода/ров):  %d\n", total - flammable_total);
    printf("  Выгорело (#):          %d\n", burnt);
    printf("  Потухло группами:      %d\n", ext);
    printf("  Осталось нетронуто:    %d\n", flammable_untouched);
    printf("  Горит на момент стопа: %d\n", burning);

    printf("  Не занято огнём:       %d%%\n",
           flammable_total > 0
               ? (100 * (flammable_total - burnt)) / flammable_total
               : 100);

    printf("\n── Задачи ──\n");
    printf("  Всего создано:  %d\n", w->tasks.count);
    printf("  Закрыто:        %d\n", tasks_done);
    printf("  Отменено:       %d\n", tasks_cancelled);
    printf("  Ждут:           %d\n", tasks_pending);
    printf("  В работе:       %d\n", tasks_active);

    printf("\n── Группы ──\n");
    printf("  Всего:          %d\n", w->teams_count);

    int back_home = 0;

    for (int i = 0; i < w->teams_count; i++) {
        if (w->teams[i].state == TEAM_IDLE &&
            w->teams[i].r == w->st_r &&
            w->teams[i].c == w->st_c) {
            back_home++;
        }
    }

    printf("  На станции:     %d\n", back_home);

    printf("\n── Сообщения ──\n");
    printf("  Доставлено:     %d\n", w->inbox.count);
    printf("  В пути:         %d\n", w->in_flight.count);
    printf("──────────────────────────\n");
}

static int do_single(const Options *o,
                     const MapData *map,
                     const Config *cfg) {
    int st_r = o->st_given ? o->st_r : 0;
    int st_c = o->st_given ? o->st_c : 0;

    if (!o->st_given && map->station_candidates_count > 0) {
        st_r = map->station_candidates[0].r;
        st_c = map->station_candidates[0].c;
    }

    if (st_r < 0 || st_r >= map->rows ||
        st_c < 0 || st_c >= map->cols) {
        fprintf(stderr, "Станция (%d,%d) вне карты\n", st_r, st_c);
        return 5;
    }

    World w;

    if (world_init(&w, map, cfg, st_r, st_c) != 0)
        return 5;

    if (o->listen_ip) {
        if (net_server_start(o->listen_ip, o->listen_port) != 0) {
            fprintf(stderr,
                    "Не удалось запустить TCP-сервер на %s:%d\n",
                    o->listen_ip,
                    o->listen_port);

            world_free(&w);
            return 6;
        }

        printf("TCP-сервер событий запущен на %s:%d\n",
               o->listen_ip,
               o->listen_port);

        fflush(stdout);
    }

    srand(o->seed);

    SimResult r;

    if (o->show_frames)
        r = run_interactive(&w, o);
    else
        r = run_quiet(&w, o);

    printf("\n");

    print_result(
        o->map_path,
        o->config_path,
        st_r,
        st_c,
        r,
        &w,
        o->seed
    );

    if (o->listen_ip) {
        char final_event[256];

        snprintf(
            final_event,
            sizeof(final_event),
            "Завершение симуляции: %s",
            sim_result_name(r)
        );

        net_publish(w.tick, final_event);
        net_server_stop();
    }

    world_free(&w);

    return 0;
}

typedef struct {
    int r;
    int c;
    SimResult result;
    int ticks;
    int burnt;
    int ext;
} ScanRow;

static int do_scan(const Options *o,
                   const MapData *map,
                   const Config *cfg) {
    if (map->station_candidates_count == 0) {
        fprintf(stderr,
                "В карте нет station_candidates для перебора\n");
        return 5;
    }

    ScanRow *rows = calloc(
        (size_t)map->station_candidates_count,
        sizeof(ScanRow)
    );

    if (!rows)
        return 5;

    printf("Перебор %d позиций станции (seed = %u)...\n\n",
           map->station_candidates_count,
           o->seed);

    for (int i = 0; i < map->station_candidates_count; i++) {
        int sr = map->station_candidates[i].r;
        int sc = map->station_candidates[i].c;

        World w;

        if (world_init(&w, map, cfg, sr, sc) != 0) {
            rows[i].r = sr;
            rows[i].c = sc;
            rows[i].result = RESULT_INTERRUPTED;
            rows[i].ticks = -1;
            rows[i].burnt = 0;
            rows[i].ext = 0;
            continue;
        }

        srand(o->seed);

        SimResult result = sim_run(&w);

        rows[i].r = sr;
        rows[i].c = sc;
        rows[i].result = result;
        rows[i].ticks = w.tick;

        int burnt = 0;
        int ext = 0;

        for (int j = 0; j < w.map->rows * w.map->cols; j++) {
            if (w.state[j] == ST_BURNT)
                burnt++;
            else if (w.state[j] == ST_EXTINGUISHED)
                ext++;
        }

        rows[i].burnt = burnt;
        rows[i].ext = ext;

        world_free(&w);

        printf("  (%2d,%2d): %-20s %4d тактов  выгорело %3d  потушено %3d\n",
               sr + 1,
               sc + 1,
               sim_result_name(result),
               rows[i].ticks,
               rows[i].burnt,
               rows[i].ext);
    }

    int best = -1;

    for (int i = 0; i < map->station_candidates_count; i++) {
        if (rows[i].result != RESULT_EXTINGUISHED)
            continue;

        if (best < 0 || rows[i].ticks < rows[best].ticks)
            best = i;
    }

    printf("\n────────── ИТОГ ПЕРЕБОРА ──────────\n");

    if (best < 0) {
        printf("Ни одна позиция не ликвидировала пожар\n");
    } else {
        printf("Лучшая станция: (%d,%d), ликвидация за %d тактов\n",
               rows[best].r + 1,
               rows[best].c + 1,
               rows[best].ticks);
    }

    printf("seed: %u\n", o->seed);
    printf("────────────────────────────────────\n");

    free(rows);

    return 0;
}

int main(int argc, char **argv) {
    Options o;

    if (parse_args(argc, argv, &o) != 0)
        return 2;

    if (o.scan_stations && o.listen_ip) {
        fprintf(stderr,
                "--listen нельзя использовать вместе с --station-scan\n");
        return 2;
    }

    Config cfg;

    if (config_load(o.config_path, &cfg) != 0)
        return 3;

    if (!o.map_path) {
        fprintf(stderr, "Укажите карту через --map\n");
        return 2;
    }

    MapData map;

    if (map_load(o.map_path, &map) != 0)
        return 4;

    int rc;

    if (o.scan_stations)
        rc = do_scan(&o, &map, &cfg);
    else
        rc = do_single(&o, &map, &cfg);

    map_free(&map);

    return rc;
}