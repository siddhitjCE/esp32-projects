#include "net_cli.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "ping/ping_sock.h"
#include "sdkconfig.h"
#include "wifi_cli.h"

static bool s_sntp_started;

void net_cli_on_got_ip(void)
{
    setenv("TZ", CONFIG_CLI_TZ, 1);
    tzset();

    if (s_sntp_started) {
        return;
    }

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&config) == ESP_OK) {
        s_sntp_started = true;
    }
}

static bool resolve_host_to_ip_addr(const char *host, ip_addr_t *out_addr)
{
    memset(out_addr, 0, sizeof(*out_addr));

#if CONFIG_LWIP_IPV6
    struct sockaddr_in6 sa6 = {0};
    if (inet_pton(AF_INET6, host, &sa6.sin6_addr) == 1) {
        ipaddr_aton(host, out_addr);
        return true;
    }
#endif

    struct addrinfo hint = {0};
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hint, &res) != 0 || res == NULL) {
        return false;
    }

    bool ok = false;
#if CONFIG_LWIP_IPV4
    if (res->ai_family == AF_INET) {
        struct in_addr addr4 = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        inet_addr_to_ip4addr(ip_2_ip4(out_addr), &addr4);
        ok = true;
    }
#endif
#if CONFIG_LWIP_IPV6
    if (!ok && res->ai_family == AF_INET6) {
        struct in6_addr addr6 = ((struct sockaddr_in6 *)res->ai_addr)->sin6_addr;
        inet6_addr_to_ip6addr(ip_2_ip6(out_addr), &addr6);
        ok = true;
    }
#endif

    freeaddrinfo(res);
    return ok;
}

/* --- ping command --- */

static void on_ping_success(esp_ping_handle_t hdl, void *args)
{
    (void)args;
    uint8_t ttl = 0;
    uint16_t seqno = 0;
    uint32_t elapsed_ms = 0;
    uint32_t recv_len = 0;
    ip_addr_t target_addr = {0};

    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &recv_len, sizeof(recv_len));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed_ms, sizeof(elapsed_ms));

    printf("%" PRIu32 " bytes from %s: icmp_seq=%" PRIu16 " ttl=%" PRIu8 " time=%" PRIu32 " ms\n",
           recv_len, ipaddr_ntoa(&target_addr), seqno, ttl, elapsed_ms);
}

static void on_ping_timeout(esp_ping_handle_t hdl, void *args)
{
    (void)args;
    uint16_t seqno = 0;
    ip_addr_t target_addr = {0};
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    printf("Request timeout for icmp_seq %" PRIu16 " (%s)\n", seqno, ipaddr_ntoa(&target_addr));
}

static void on_ping_end(esp_ping_handle_t hdl, void *args)
{
    SemaphoreHandle_t done_sem = (SemaphoreHandle_t)args;
    uint32_t transmitted = 0;
    uint32_t received = 0;
    uint32_t total_ms = 0;
    ip_addr_t target_addr = {0};

    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &transmitted, sizeof(transmitted));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &total_ms, sizeof(total_ms));

    uint32_t loss = (transmitted > 0) ? ((transmitted - received) * 100U) / transmitted : 0U;
    printf("--- %s ping statistics ---\n", ipaddr_ntoa(&target_addr));
    printf("%" PRIu32 " transmitted, %" PRIu32 " received, %" PRIu32 "%% loss, time %" PRIu32 " ms\n",
           transmitted, received, loss, total_ms);

    esp_ping_delete_session(hdl);
    xSemaphoreGive(done_sem);
}

static struct {
    struct arg_int *count;
    struct arg_int *interval_ms;
    struct arg_int *timeout_ms;
    struct arg_int *size;
    struct arg_str *host;
    struct arg_end *end;
} s_ping_args;

static int cmd_ping(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_ping_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_ping_args.end, argv[0]);
        return 1;
    }

    if (!wifi_cli_is_connected()) {
        printf("Wi-Fi is not connected.\n");
        return 1;
    }

    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    config.count = 4;
    config.interval_ms = 500;
    config.timeout_ms = 1000;
    config.data_size = 32;

    if (s_ping_args.count->count > 0) {
        int c = s_ping_args.count->ival[0];
        config.count = (c < 1) ? 1 : (c > 50 ? 50 : (uint32_t)c);
    }
    if (s_ping_args.interval_ms->count > 0) {
        int iv = s_ping_args.interval_ms->ival[0];
        config.interval_ms = (iv < 100) ? 100 : (uint32_t)iv;
    }
    if (s_ping_args.timeout_ms->count > 0) {
        int to = s_ping_args.timeout_ms->ival[0];
        config.timeout_ms = (to < 100) ? 100 : (uint32_t)to;
    }
    if (s_ping_args.size->count > 0) {
        int sz = s_ping_args.size->ival[0];
        config.data_size = (sz < 0) ? 0 : (sz > 1400 ? 1400 : (uint32_t)sz);
    }

    const char *host = s_ping_args.host->sval[0];
    if (!resolve_host_to_ip_addr(host, &config.target_addr)) {
        printf("ping: cannot resolve \"%s\"\n", host);
        return 1;
    }

    SemaphoreHandle_t done_sem = xSemaphoreCreateBinary();
    if (done_sem == NULL) {
        printf("Out of memory\n");
        return 1;
    }

    printf("PING %s (%s): %" PRIu32 " data bytes\n",
           host, ipaddr_ntoa(&config.target_addr), config.data_size);

    esp_ping_callbacks_t cbs = {
        .cb_args = done_sem,
        .on_ping_success = on_ping_success,
        .on_ping_timeout = on_ping_timeout,
        .on_ping_end = on_ping_end,
    };

    esp_ping_handle_t ping = NULL;
    esp_err_t err = esp_ping_new_session(&config, &cbs, &ping);
    if (err != ESP_OK) {
        vSemaphoreDelete(done_sem);
        printf("Failed to start ping (%s)\n", esp_err_to_name(err));
        return 1;
    }

    err = esp_ping_start(ping);
    if (err != ESP_OK) {
        esp_ping_delete_session(ping);
        vSemaphoreDelete(done_sem);
        printf("Failed to run ping (%s)\n", esp_err_to_name(err));
        return 1;
    }

    uint32_t max_wait_ms = config.count * (config.interval_ms + config.timeout_ms) + 5000U;
    if (xSemaphoreTake(done_sem, pdMS_TO_TICKS(max_wait_ms)) != pdTRUE) {
        esp_ping_stop(ping);
        xSemaphoreTake(done_sem, pdMS_TO_TICKS(2000));
        printf("Ping session timed out waiting for completion.\n");
    }

    vSemaphoreDelete(done_sem);
    return 0;
}

/* --- nslookup command --- */

static struct {
    struct arg_str *host;
    struct arg_end *end;
} s_nslookup_args;

static int cmd_nslookup(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_nslookup_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_nslookup_args.end, argv[0]);
        return 1;
    }

    if (!wifi_cli_is_connected()) {
        printf("Wi-Fi is not connected.\n");
        return 1;
    }

    const char *host = s_nslookup_args.host->sval[0];
    struct addrinfo hint = {0};
    struct addrinfo *res = NULL;
    int gai_err = getaddrinfo(host, NULL, &hint, &res);
    if (gai_err != 0 || res == NULL) {
        printf("DNS lookup failed for \"%s\" (err=%d)\n", host, gai_err);
        return 1;
    }

    char ip_str[INET6_ADDRSTRLEN] = {0};
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            struct sockaddr_in *sa4 = (struct sockaddr_in *)p->ai_addr;
            if (inet_ntop(AF_INET, &sa4->sin_addr, ip_str, sizeof(ip_str))) {
                printf("A    %s\n", ip_str);
            }
        } else if (p->ai_family == AF_INET6) {
            struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)p->ai_addr;
            if (inet_ntop(AF_INET6, &sa6->sin6_addr, ip_str, sizeof(ip_str))) {
                printf("AAAA %s\n", ip_str);
            }
        }
    }

    freeaddrinfo(res);
    return 0;
}

/* --- http command --- */

static struct {
    struct arg_int *max_bytes;
    struct arg_str *url;
    struct arg_end *end;
} s_http_args;

static int cmd_http(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_http_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_http_args.end, argv[0]);
        return 1;
    }

    if (!wifi_cli_is_connected()) {
        printf("Wi-Fi is not connected.\n");
        return 1;
    }

    const char *url = s_http_args.url->sval[0];
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        printf("URL must start with http:// or https://\n");
        return 1;
    }

    int max_bytes = 2048;
    if (s_http_args.max_bytes->count > 0) {
        int val = s_http_args.max_bytes->ival[0];
        max_bytes = (val < 64) ? 64 : (val > 16384 ? 16384 : val);
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        printf("Failed to initialize HTTP client\n");
        return 1;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        printf("HTTP open failed: %s\n", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return 1;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    printf("HTTP %d (content_length=%" PRId64 ")\n", status, content_len);

    char buf[257];
    int total = 0;
    while (total < max_bytes) {
        int want = (int)(sizeof(buf) - 1);
        if (want > max_bytes - total) {
            want = max_bytes - total;
        }
        int r = esp_http_client_read(client, buf, want);
        if (r < 0) {
            printf("\n[read error: %d]\n", r);
            break;
        }
        if (r == 0) {
            break;
        }
        buf[r] = '\0';
        fwrite(buf, 1, (size_t)r, stdout);
        total += r;
    }
    if (total == max_bytes) {
        printf("\n...[truncated at %d bytes]...\n", max_bytes);
    } else {
        printf("\n");
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return 0;
}

/* --- time command --- */

static int cmd_time(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    setenv("TZ", CONFIG_CLI_TZ, 1);
    tzset();

    time_t now = time(NULL);
    if (now < 1700000000 && wifi_cli_is_connected()) {
        printf("Waiting for SNTP sync...\n");
        esp_netif_sntp_sync_wait(pdMS_TO_TICKS(5000));
        now = time(NULL);
    }

    if (now < 1700000000) {
        printf("Clock not yet synced via NTP (uptime-based epoch: %lld).\n", (long long)now);
        return 1;
    }

    struct tm local_tm = {0};
    struct tm utc_tm = {0};
    localtime_r(&now, &local_tm);
    gmtime_r(&now, &utc_tm);

    char local_buf[64];
    char utc_buf[64];
    strftime(local_buf, sizeof(local_buf), "%Y-%m-%d %H:%M:%S %Z", &local_tm);
    strftime(utc_buf, sizeof(utc_buf), "%Y-%m-%d %H:%M:%S UTC", &utc_tm);

    printf("Local (%s): %s\n", CONFIG_CLI_TZ, local_buf);
    printf("UTC            : %s\n", utc_buf);
    return 0;
}

void net_cli_register_commands(void)
{
    s_ping_args.count = arg_int0("c", "count", "<n>", "Number of echo requests (default 4)");
    s_ping_args.interval_ms = arg_int0("i", "interval", "<ms>", "Interval in ms (default 500)");
    s_ping_args.timeout_ms = arg_int0("W", "timeout", "<ms>", "Timeout per packet in ms (default 1000)");
    s_ping_args.size = arg_int0("s", "size", "<bytes>", "Payload bytes (default 32)");
    s_ping_args.host = arg_str1(NULL, NULL, "<host>", "IP address or hostname");
    s_ping_args.end = arg_end(2);

    const esp_console_cmd_t ping_cmd = {
        .command = "ping",
        .help = "Send ICMP echo requests to a host or IP",
        .hint = NULL,
        .func = &cmd_ping,
        .argtable = &s_ping_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&ping_cmd));

    s_nslookup_args.host = arg_str1(NULL, NULL, "<host>", "Hostname to resolve");
    s_nslookup_args.end = arg_end(1);

    const esp_console_cmd_t nslookup_cmd = {
        .command = "nslookup",
        .help = "Resolve DNS records for a hostname",
        .hint = NULL,
        .func = &cmd_nslookup,
        .argtable = &s_nslookup_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&nslookup_cmd));

    s_http_args.max_bytes = arg_int0("n", "max-bytes", "<bytes>", "Max response bytes to print (default 2048)");
    s_http_args.url = arg_str1(NULL, NULL, "<url>", "http:// or https:// URL");
    s_http_args.end = arg_end(2);

    const esp_console_cmd_t http_cmd = {
        .command = "http",
        .help = "Fetch an HTTP or HTTPS URL and print the response",
        .hint = NULL,
        .func = &cmd_http,
        .argtable = &s_http_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&http_cmd));

    const esp_console_cmd_t time_cmd = {
        .command = "time",
        .help = "Show NTP-synchronized local and UTC time",
        .hint = NULL,
        .func = &cmd_time,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&time_cmd));
}
