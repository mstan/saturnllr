#include "perf_query.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
typedef SOCKET QuerySocket;
#define QUERY_CLOSED INVALID_SOCKET
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int QuerySocket;
#define QUERY_CLOSED (-1)
#endif

struct SaturnPerfQuery {
    QuerySocket listener, client;
    FILE *reply;
    char request[64], output[32768];
    size_t received, written, available;
};

static void close_socket(QuerySocket socket)
{
    if (socket == QUERY_CLOSED)
        return;
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

static bool nonblocking(QuerySocket socket)
{
#ifdef _WIN32
    u_long yes = 1;
    return ioctlsocket(socket, FIONBIO, &yes) == 0;
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static bool pending_io(void)
{
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

static void release_client(SaturnPerfQuery *query)
{
    close_socket(query->client);
    query->client = QUERY_CLOSED;
    if (query->reply)
        fclose(query->reply);
    query->reply = NULL;
    query->received = query->written = query->available = 0;
}

SaturnPerfQuery *saturn_perf_query_open(unsigned port)
{
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return NULL;
#endif
    SaturnPerfQuery *query = calloc(1, sizeof(*query));
    if (!query) {
#ifdef _WIN32
        WSACleanup();
#endif
        return NULL;
    }
    query->client = QUERY_CLOSED;
    query->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)port);
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (query->listener == QUERY_CLOSED || !nonblocking(query->listener) ||
        bind(query->listener, (const struct sockaddr *)&local, sizeof(local)) != 0 ||
        listen(query->listener, 1) != 0) {
        saturn_perf_query_close(query);
        return NULL;
    }
    return query;
}

static bool receive_request(SaturnPerfQuery *query, const SaturnMachine *machine, SaturnHostSampler *sampler)
{
    const int amount = (int)recv(query->client, query->request + query->received,
                                 (int)(sizeof(query->request) - query->received), 0);
    if (amount <= 0)
        return amount < 0 && pending_io();
    query->received += (size_t)amount;
    char *line_end = memchr(query->request, '\n', query->received);
    if (!line_end)
        return query->received < sizeof(query->request);
    if (line_end > query->request && line_end[-1] == '\r')
        --line_end;
    if (memchr(query->request, '\0', (size_t)(line_end - query->request)))
        return false;
    *line_end = '\0';
    SaturnPerfWindow window = {0};
    if (!saturn_perf_parse_window(query->request, &window))
        return false;
    /* A report is captured at a field boundary. The response is drained
       across later fields so a slow client cannot stall the runner. */
    query->reply = tmpfile();
    return query->reply && saturn_perf_report(query->reply, machine, sampler, window) &&
           fseek(query->reply, 0, SEEK_SET) == 0;
}

static bool send_reply(SaturnPerfQuery *query)
{
    if (query->written == query->available) {
        query->available = fread(query->output, 1, sizeof(query->output), query->reply);
        query->written = 0;
        if (!query->available)
            return false;
    }
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    const int amount = (int)send(query->client, query->output + query->written,
                                 (int)(query->available - query->written), flags);
    if (amount <= 0)
        return amount < 0 && pending_io();
    query->written += (size_t)amount;
    return true;
}

void saturn_perf_query_poll(SaturnPerfQuery *query, const SaturnMachine *machine, SaturnHostSampler *sampler)
{
    if (!query)
        return;
    if (query->client == QUERY_CLOSED) {
        query->client = accept(query->listener, NULL, NULL);
        if (query->client == QUERY_CLOSED)
            return;
        if (!nonblocking(query->client)) {
            release_client(query);
            return;
        }
#ifdef SO_NOSIGPIPE
        const int yes = 1;
        if (setsockopt(query->client, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) != 0) {
            release_client(query);
            return;
        }
#endif
    }
    const bool keep = query->reply ? send_reply(query) : receive_request(query, machine, sampler);
    if (!keep)
        release_client(query);
}

void saturn_perf_query_close(SaturnPerfQuery *query)
{
    if (!query)
        return;
    release_client(query);
    close_socket(query->listener);
    free(query);
#ifdef _WIN32
    WSACleanup();
#endif
}
