#include "../src/platform/thread.h"
#include "../src/update/checker.h"
#include "../src/update/manifest.h"
#include <arpa/inet.h>
#include <criterion/criterion.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t server_pid = -1;
static int server_port;

static int reserve_port(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  cr_assert_neq(fd, -1);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in address = {0};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  cr_assert_eq(bind(fd, (struct sockaddr *)&address, sizeof(address)), 0);

  socklen_t length = sizeof(address);
  cr_assert_eq(getsockname(fd, (struct sockaddr *)&address, &length), 0);
  int port = ntohs(address.sin_port);
  close(fd);
  return port;
}

static void setup_server(void) {
  server_port = reserve_port();
  server_pid = fork();
  cr_assert_neq(server_pid, -1);
  if (server_pid == 0) {
    char port_text[16];
    snprintf(port_text, sizeof(port_text), "%d", server_port);
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd >= 0) {
      dup2(null_fd, STDOUT_FILENO);
      dup2(null_fd, STDERR_FILENO);
      close(null_fd);
    }
    static const char script[] =
        "import http.server,sys\n"
        "BODY=b'{\"schema\":1}'\n"
        "ASSET=b'asset-body-1234567890'\n"
        "class H(http.server.BaseHTTPRequestHandler):\n"
        " def log_message(self,*args): pass\n"
        " def do_GET(self):\n"
        "  if self.path=='/asset':\n"
        "   self.send_response(200); self.send_header('Content-Length',str(len(ASSET))); self.end_headers(); self.wfile.write(ASSET); return\n"
        "  if self.path=='/asset-redirect':\n"
        "   self.send_response(302); self.send_header('Location','/asset'); self.end_headers(); return\n"
        "  if self.path=='/asset-cross':\n"
        "   self.send_response(302); self.send_header('Location','http://localhost:'+sys.argv[1]+'/asset'); self.end_headers(); return\n"
        "  if self.path=='/redirect':\n"
        "   self.send_response(302); self.send_header('Location','/update.json'); self.end_headers(); return\n"
        "  if self.path=='/cross':\n"
        "   self.send_response(302); self.send_header('Location','http://localhost:'+sys.argv[1]+'/update.json'); self.end_headers(); return\n"
        "  if self.path=='/missing': self.send_error(404); return\n"
        "  if self.path=='/error': self.send_error(500); return\n"
        "  if self.path=='/too-big':\n"
        "   body=b'x'*300000\n"
        "   self.send_response(200); self.send_header('Content-Length',str(len(body))); self.end_headers(); self.wfile.write(body); return\n"
        "  if self.path!='/update.json': self.send_error(404); return\n"
        "  if self.headers.get('If-None-Match')=='\"v1\"':\n"
        "   self.send_response(304); self.send_header('ETag','\"v1\"'); self.end_headers(); return\n"
        "  self.send_response(200)\n"
        "  self.send_header('Content-Length',str(len(BODY)))\n"
        "  self.send_header('ETag','\"v1\"')\n"
        "  self.end_headers(); self.wfile.write(BODY)\n"
        "http.server.ThreadingHTTPServer(('127.0.0.1',int(sys.argv[1])),H).serve_forever()\n";
    execlp("python3", "python3", "-c", script, port_text, (char *)NULL);
    _exit(127);
  }

  char url[128];
  for (int attempt = 0; attempt < 100; attempt++) {
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/update.json", server_port);
    char body[1024];
    size_t size = 0;
    char etag[64];
    char error[128];
    if (cdm_update_fetch(url, NULL, "cdm-test", NULL, body, sizeof(body),
                         &size, etag, sizeof(etag), error, sizeof(error)) ==
        CDM_UPDATE_FETCH_OK)
      return;
    dm_thread_sleep_ms(20);
  }
  cr_assert_fail("local update server did not start");
}

static void teardown_server(void) {
  if (server_pid > 0) {
    kill(server_pid, SIGTERM);
    waitpid(server_pid, NULL, 0);
    server_pid = -1;
  }
}

TestSuite(update_checker, .init = setup_server, .fini = teardown_server);

static CdmUpdateFetchResult fetch_path(const char *path, const char *etag,
                                       char *body, size_t capacity,
                                       size_t *size, char *new_etag,
                                       size_t etag_size, char *error,
                                       size_t error_size) {
  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", server_port, path);
  return cdm_update_fetch(url, etag, "cdm-test", NULL, body, capacity, size,
                          new_etag, etag_size, error, error_size);
}

Test(update_checker, fetch_ok_and_etag) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/update.json", NULL, body, sizeof(body), &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_OK);
  cr_assert_eq(size, strlen("{\"schema\":1}"));
  cr_assert_str_eq(body, "{\"schema\":1}");
  cr_assert_str_eq(etag, "\"v1\"");
}

Test(update_checker, conditional_get_returns_not_modified) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/update.json", "\"v1\"", body, sizeof(body), &size,
                          etag, sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_NOT_MODIFIED);
  cr_assert_eq(size, 0);
  cr_assert_str_eq(etag, "\"v1\"");
}

Test(update_checker, same_host_redirect_is_followed) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/redirect", NULL, body, sizeof(body), &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_OK);
  cr_assert_str_eq(body, "{\"schema\":1}");
}

Test(update_checker, cross_host_redirect_is_rejected) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/cross", NULL, body, sizeof(body), &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_ERROR);
  cr_assert(strstr(error, "different host") != NULL, "%s", error);
}

Test(update_checker, platform_feed_matches_channel_and_host) {
  char url[256];
  cdm_update_platform_url("rc", "linux", "x86_64", url, sizeof(url));
  cr_assert_str_eq(url, "https://github.com/ast4alys/cdm/releases/latest/download/update-rc-linux-x86_64.json");
  cdm_update_platform_url("rc", "windows", "x86_64", url, sizeof(url));
  cr_assert_str_eq(url, "https://github.com/ast4alys/cdm/releases/latest/download/update-rc-windows-x86_64.json");
  cdm_update_platform_url("stable", "linux", "x86_64", url, sizeof(url));
  cr_assert_str_eq(url, "https://github.com/ast4alys/cdm/releases/latest/download/update-stable-linux-x86_64.json");
}

Test(update_checker, http_errors_are_rejected) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/missing", NULL, body, sizeof(body), &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_NOT_FOUND);
  cr_assert(strstr(error, "404") != NULL, "%s", error);
  cr_assert_eq(fetch_path("/error", NULL, body, sizeof(body), &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_ERROR);
  cr_assert(strstr(error, "500") != NULL, "%s", error);
}

Test(update_checker, oversized_response_is_rejected) {
  char *body = malloc(CDM_UPDATE_MANIFEST_MAX_BYTES + 1);
  cr_assert_not_null(body);
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_eq(fetch_path("/too-big", NULL, body,
                          CDM_UPDATE_MANIFEST_MAX_BYTES + 1, &size, etag,
                          sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_TOO_LARGE);
  cr_assert(strstr(error, "256 KiB") != NULL, "%s", error);
  free(body);
}

Test(update_checker, non_loopback_http_is_rejected_without_a_request) {
  char body[1024];
  size_t size = 0;
  char etag[64] = {0};
  char error[128] = {0};
  cr_assert_not(cdm_update_url_allowed("http://example.com/update.json"));
  cr_assert(cdm_update_url_allowed("https://example.com/update.json"));
  cr_assert(cdm_update_url_allowed("http://127.0.0.1/update.json"));
  cr_assert_eq(cdm_update_fetch("http://example.com/update.json", NULL, NULL,
                                NULL, body, sizeof(body), &size, etag,
                                sizeof(etag), error, sizeof(error)),
               CDM_UPDATE_FETCH_INSECURE);
}

Test(update_checker, default_url_follows_channel) {
  char url[512];
  cdm_update_default_url("stable", url, sizeof(url));
  cr_assert(strstr(url, "update-stable.json") != NULL, "%s", url);
  cdm_update_default_url("rc", url, sizeof(url));
  cr_assert(strstr(url, "update-rc.json") != NULL, "%s", url);
  cr_assert(cdm_update_url_allowed(url));
}

static void download_path(const char *path, const char *destination,
                          unsigned long long expected_size,
                          CdmUpdateFetchResult *result, char *error,
                          size_t error_size) {
  char url[256];
  snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", server_port, path);
  *result = cdm_update_download(url, destination, expected_size, NULL, error,
                                error_size);
}

Test(update_checker, download_streams_and_secures_the_asset) {
  char destination[] = "/tmp/cdm-download-XXXXXX";
  int probe = mkstemp(destination);
  cr_assert_neq(probe, -1);
  close(probe);
  unlink(destination);

  char error[128] = {0};
  CdmUpdateFetchResult result;
  download_path("/asset", destination, strlen("asset-body-1234567890"),
                &result, error, sizeof(error));
  cr_assert_eq(result, CDM_UPDATE_FETCH_OK, "%s", error);

  FILE *file = fopen(destination, "rb");
  cr_assert_not_null(file);
  char content[64] = {0};
  size_t got = fread(content, 1, sizeof(content) - 1, file);
  fclose(file);
  content[got] = '\0';
  cr_assert_str_eq(content, "asset-body-1234567890");

  struct stat info;
  cr_assert_eq(stat(destination, &info), 0);
  cr_assert_eq(info.st_mode & 0777, 0600);
  unlink(destination);
}

Test(update_checker, download_rejects_a_size_over_the_manifest) {
  char destination[] = "/tmp/cdm-download-XXXXXX";
  int probe = mkstemp(destination);
  cr_assert_neq(probe, -1);
  close(probe);
  unlink(destination);

  char error[128] = {0};
  CdmUpdateFetchResult result;
  download_path("/asset", destination, 4, &result, error, sizeof(error));
  cr_assert_eq(result, CDM_UPDATE_FETCH_TOO_LARGE);
  cr_assert(strstr(error, "larger") != NULL, "%s", error);
  cr_assert_neq(access(destination, F_OK), 0);
}

Test(update_checker, download_follows_same_host_redirects_only) {
  char destination[] = "/tmp/cdm-download-XXXXXX";
  int probe = mkstemp(destination);
  cr_assert_neq(probe, -1);
  close(probe);
  unlink(destination);

  char error[128] = {0};
  CdmUpdateFetchResult result;
  download_path("/asset-redirect", destination,
                strlen("asset-body-1234567890"), &result, error,
                sizeof(error));
  cr_assert_eq(result, CDM_UPDATE_FETCH_OK, "%s", error);
  unlink(destination);

  download_path("/asset-cross", destination, strlen("asset-body-1234567890"),
                &result, error, sizeof(error));
  cr_assert_eq(result, CDM_UPDATE_FETCH_ERROR);
  cr_assert(strstr(error, "different host") != NULL, "%s", error);
  cr_assert_neq(access(destination, F_OK), 0);
}
