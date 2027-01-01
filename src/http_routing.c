#include "forge/http.h"
#include "http_internal.h"
#include <string.h>

static const struct {
    const char *path, *body;
} routes[] = {
    {"/", "{\"msg\":\"Hello, World\"}"},
    {"/api/health", "{\"status\":\"ok\"}"},
    {"/api/users", "{\"users\":[{\"id\":1,\"name\":\"alice\"},{\"id\":2,\"name\":\"bob\"}]}"},
    {"/api/users/1", "{\"id\":1,\"name\":\"alice\",\"role\":\"admin\"}"},
    {"/api/posts", "{\"posts\":[{\"id\":10,\"title\":\"Forge\"},{\"id\":11,\"title\":\"Bench\"}]}"},
    {"/api/metrics", "{\"cpu\":0.12,\"mem_mb\":2.4,\"rps\":13000}"},
    {"/api/version", "{\"forge\":\"0.3.0\",\"bench\":\"routing\"}"},
    {"/static/app.js", "// bundled app placeholder"},
    {"/static/style.css", "body{margin:0}"},
};

static fr_http_response_t *route_request(const char *head, size_t len) {
    char method[16], path[512];
    if (!fr_http_parse_request_line(head, len, method, sizeof(method), path, sizeof(path))) return NULL;
    const char *body = "{\"error\":\"not_found\"}";
    for (size_t i = 0; i < sizeof(routes) / sizeof(*routes); i++)
        if (strcmp(routes[i].path, path) == 0) body = routes[i].body;
    return fr_http_response_new("Content-Type: application/json\r\n", body);
}

void fr_http_serve_routing_mt(int64_t port, int64_t threads) {
    int64_t server = fr_http_listen(port);
    fr_http_server_state_t *srv = fr_http_state(server);
    if (!srv) return;
    srv->route = route_request;
    fr_http_serve_workers(server, threads, 0, 0);
}
