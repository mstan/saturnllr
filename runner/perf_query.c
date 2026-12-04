#include "perf_query.h"
#if SATURNLLR_DEBUG_RINGS
#include "saturnllr/machine.h"
#include "diagnostics_server.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define query_pid _getpid
#else
#include <unistd.h>
#define query_pid getpid
#endif

struct SaturnPerfQuery {
    DiagServer *server;
    const SaturnMachine *machine;
    SaturnHostSampler *sampler;
    FILE *reply;
    bool finish, paused, quit;
    uint64_t stop_frame;
    SaturnReviewCapture capture;
    SaturnReviewReleaseInput release_input;
    void *capture_user;
};

static void status(SaturnPerfQuery *query)
{
    char response[256];
    snprintf(response, sizeof(response),
             "{\"ok\":true,\"pid\":%lu,\"paused\":%s,\"frame\":%" PRIu64 "}",
             (unsigned long)query_pid(), query->paused ? "true" : "false",
             saturn_machine_frame_count(query->machine));
    diag_server_reply(query->server, response);
    query->finish = true;
}

static void request(void *user, DiagServer *server, const char *line)
{
    SaturnPerfQuery *query = user;
    /* The original endpoint accepts one request per connection. */
    if (query->reply || query->finish)
        return;
    if (!strcmp(line, "status")) {
        status(query);
    } else if (!strcmp(line, "pause")) {
        query->paused = true;
        query->stop_frame = 0;
        status(query);
    } else if (!strcmp(line, "resume")) {
        query->paused = false;
        query->stop_frame = 0;
        status(query);
    } else if (!strncmp(line, "run_to ", 7)) {
        char *end;
        errno = 0;
        const uint64_t frame = strtoull(line + 7, &end, 10);
        if (errno || line[7] < '0' || line[7] > '9' || *end ||
            frame <= saturn_machine_frame_count(query->machine)) {
            diag_server_reply(server, "{\"ok\":false,\"error\":\"Expected a future frame\"}");
            query->finish = true;
        } else {
            query->stop_frame = frame;
            query->paused = false;
            status(query);
        }
    } else if (!strcmp(line, "quit")) {
        query->quit = true;
        status(query);
    } else if (!strcmp(line, "input_live")) {
        if (query->release_input)
            query->release_input(query->capture_user);
        diag_server_reply(server, "{\"ok\":true}");
        query->finish = true;
    } else if (!strncmp(line, "capture ", 8)) {
        const bool ok = query->capture && line[8] &&
                        query->capture(query->capture_user, query->machine, line + 8);
        diag_server_reply(server, ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"Capture failed\"}");
        query->finish = true;
    } else {
        SaturnPerfWindow window = {0};
        if (strlen(line) > 63 || !saturn_perf_parse_window(line, &window)) {
            diag_server_disconnect(server);
            return;
        }
        /* Preserve field-boundary snapshots and bounded file-backed streaming;
         * the shared service owns sockets, framing and nonblocking delivery. */
        query->reply = tmpfile();
        if (!query->reply || !saturn_perf_report(query->reply, query->machine, query->sampler, window) ||
            fseek(query->reply, 0, SEEK_SET) != 0) {
            if (query->reply)
                fclose(query->reply);
            query->reply = NULL;
            diag_server_disconnect(server);
        }
    }
}

SaturnPerfQuery *saturn_perf_query_open(unsigned port)
{
    SaturnPerfQuery *query = calloc(1, sizeof(*query));
    if (!query)
        return NULL;
    query->server = diag_server_create((uint16_t)port);
    if (!query->server || !diag_server_protocol(query->server, 4095, 65536, NULL, NULL) ||
        !diag_server_raw_handler(query->server, request, query)) {
        saturn_perf_query_close(query);
        return NULL;
    }
    return query;
}

void saturn_perf_query_review(SaturnPerfQuery *query, bool paused, SaturnReviewCapture capture,
                              SaturnReviewReleaseInput release_input, void *user)
{
    if (query) {
        query->paused = paused;
        query->capture = capture;
        query->release_input = release_input;
        query->capture_user = user;
    }
}

bool saturn_perf_query_paused(const SaturnPerfQuery *query) { return query && query->paused; }
bool saturn_perf_query_quit(const SaturnPerfQuery *query)
{
    return query && query->quit && !diag_server_pending_output(query->server);
}

void saturn_perf_query_poll(SaturnPerfQuery *query, const SaturnMachine *machine, SaturnHostSampler *sampler)
{
    if (!query)
        return;
    query->machine = machine;
    query->sampler = sampler;
    if (query->stop_frame && saturn_machine_frame_count(machine) >= query->stop_frame) {
        query->paused = true;
        query->stop_frame = 0;
    }
    diag_server_poll(query->server);
    if (!diag_server_connected(query->server)) {
        if (query->reply)
            fclose(query->reply);
        query->reply = NULL;
        query->finish = false;
    } else if (!diag_server_pending_output(query->server)) {
        if (query->finish) {
            diag_server_disconnect(query->server);
            diag_server_poll(query->server);
            query->finish = false;
        } else if (query->reply) {
            char output[32768];
            const size_t amount = fread(output, 1, sizeof(output), query->reply);
            if (amount && diag_server_write(query->server, output, amount))
                return;
            fclose(query->reply);
            query->reply = NULL;
            diag_server_disconnect(query->server);
        }
    }
}

void saturn_perf_query_close(SaturnPerfQuery *query)
{
    if (query) {
        if (query->reply)
            fclose(query->reply);
        diag_server_destroy(query->server);
        free(query);
    }
}
#endif
