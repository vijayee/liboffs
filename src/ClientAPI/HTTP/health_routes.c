//
// Created by victor on 5/26/25.
//
#include "health_routes.h"
#include "http_request.h"
#include "http_response.h"
#include "../../Metrics/metrics.h"
#include <cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <http_parser.h>

/* True when the request's query string enables the given parameter: either a
   bare token ("?churn") or "churn=1". Any other value ("?churn=0") is treated
   as NOT enabled. Parameters are '&'-separated. Mirrors block_routes.c's
   _query_has_param. */
static int _query_has_param(const char* query_string, const char* name) {
  if (query_string == NULL) return 0;
  size_t name_len = strlen(name);
  const char* cursor = query_string;
  while (*cursor != '\0') {
    const char* separator = strchr(cursor, '&');
    size_t token_len = separator != NULL ? (size_t)(separator - cursor) : strlen(cursor);
    if (token_len == name_len && strncmp(cursor, name, name_len) == 0) {
      return 1;
    }
    if (token_len > name_len && strncmp(cursor, name, name_len) == 0 &&
        cursor[name_len] == '=') {
      return token_len == name_len + 2 && cursor[name_len + 1] == '1';
    }
    if (separator == NULL) break;
    cursor = separator + 1;
  }
  return 0;
}

static int _health_middleware(http_request_t* request, http_response_t* response,
                              void* user_data) {
  if (request->method != HTTP_GET || strcmp(request->path, "/health") != 0) {
    return 0;
  }

  const health_context_t* ctx = (const health_context_t*)user_data;
  health_data_t data = health_data_collect(ctx);

  uint8_t include_churn_ring = _query_has_param(request->query_string, "churn") ? 1 : 0;
  cJSON* json = health_data_to_json_ex(&data, include_churn_ring);
  metrics_registry_to_json(json);
  char* json_str = cJSON_Print(json);
  cJSON_Delete(json);

  if (json_str == NULL) {
    http_response_set_status(response, HTTP_STATUS_INTERNAL_SERVER_ERROR);
    http_response_end(response);
    return 1;
  }

  http_response_set_status(response, HTTP_STATUS_OK);
  http_response_set_header(response, "Content-Type", "application/json");
  http_response_write(response, json_str, strlen(json_str));
  http_response_end(response);
  free(json_str);
  return 1;
}

void health_routes_register(http_server_t* server, const health_context_t* ctx) {
  http_server_use(server, _health_middleware, (void*)ctx, NULL);
}
