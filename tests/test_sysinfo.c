/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The readings and the panel, without a dock. */
#undef NDEBUG
#include <assert.h>

#include "../src/sysinfo.c"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static void put_file(const char *path, const char *text, mode_t mode)
{
    assert(tam_fs_write_atomic(path, text, strlen(text), 0, mode) >= 0);
}

static void test_readings(void)
{
    OWNED char *short_up = sysinfo_uptime(90 * 60);
    OWNED char *long_up = sysinfo_uptime(26 * 3600 + 15 * 60);
    assert(!strcmp(short_up, "1h 30m"));
    assert(!strcmp(long_up, "1d 2h 15m"));

    const double prev[] = {100, 20, 30, 40, 10, 0, 0};
    const double cur[] = {200, 40, 50, 60, 20, 0, 0};
    const double usage = sysinfo_cpu_usage(prev, cur, 5);
    assert(usage > 80.0 && usage < 85.0);
    assert(sysinfo_cpu_usage(prev, prev, 5) < 0.0);

    assert(!is_copyable_value(NULL) && !is_copyable_value(""));
    assert(!is_copyable_value("--") && is_copyable_value("Test CPU"));

    tam_jtree *temps = tam_jtree_new_object();
    tam_jtree_object_add(temps, "cpu", tam_jtree_new_null());
    tam_jtree_object_add(temps, "gpu", tam_jtree_new_double(51.2));
    OWNED char *none = format_temp(temps, "cpu");
    OWNED char *missing = format_temp(temps, "nvme");
    OWNED char *gpu = format_temp(temps, "gpu");
    assert(!strcmp(none, "--") && !strcmp(missing, "--"));
    assert(!strcmp(gpu, "51.2\xc2\xb0""C"));
    tam_jtree_put(temps);
}

/* The computer itself, with a private cache that only we can read. */
static void test_probe(const char *runtime)
{
    assert(setenv("XDG_RUNTIME_DIR", runtime, 1) == 0);
    tam_jtree *first = sysinfo_probe("performance", true);
    tam_jtree *again = sysinfo_probe(NULL, false);
    static const char *const parts[] = {
        "system", "cpu", "gpu", "temperatures", "memory", "storage", "network", "io"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(parts); i++) {
        assert(tam_jtree_object_get(first, parts[i]) != NULL);
        assert(tam_jtree_object_get(again, parts[i]) != NULL);
    }
    assert(!strcmp(tam_jtree_str(tam_jtree_object_get(first, "cpu"),
        "power_profile", ""), "performance"));
    tam_jtree_put(first);
    tam_jtree_put(again);
    static const char *const files[] = {
        "tamlinux/sysinfo/static_cache.json", "tamlinux/sysinfo/cpu_stat.json"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(files); i++) {
        OWNED char *path = format("%s/%s", runtime, files[i]);
        struct stat st;
        assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    }
    OWNED char *folder = format("%s/tamlinux/sysinfo", runtime);
    struct stat st;
    assert(stat(folder, &st) == 0 && (st.st_mode & 0777) == 0700);
}

static void test_panel(const char *tmp)
{
    OWNED char *path = format("%s/fixture.json", tmp);
    const char *body =
        "{\"system\":{\"vendor\":\"Test\",\"product\":\"Box\",\"board\":\"MB\","
        "\"bios_version\":\"1\",\"bios_date\":\"2026\",\"ec_version\":\"--\","
        "\"chassis\":\"Desktop (x86_64)\",\"kernel\":\"Linux 7.3\",\"uptime\":\"1h 0m\"},"
        "\"cpu\":{\"model\":\"Test CPU\",\"topology\":\"8C / 16T\",\"usage_percent\":3.0,"
        "\"load_avg\":\"0.1, 0.2, 0.3\",\"governor\":\"performance\",\"cache\":\"32K / 1M\","
        "\"avg_freq_mhz\":3000,\"min_limit_mhz\":400,\"max_limit_mhz\":4500,"
        "\"power_profile\":\"balanced\",\"temp_c\":42.0},"
        "\"gpu\":{\"model\":\"GPU\",\"power_w\":12.0,\"clock_mhz\":1000,\"voltage_v\":1.0},"
        "\"temperatures\":{\"cpu\":42.0,\"gpu\":40.0,\"nvme\":null,\"wifi\":null,\"lan1\":null,\"lan2\":null},"
        "\"memory\":{\"total_gb\":32.0,\"used_gb\":10.0,\"avail_gb\":22.0,\"used_percent\":31.0,"
        "\"swap_total_gb\":8.0,\"swap_used_gb\":0.0,\"swap_used_percent\":0.0},"
        "\"storage\":{\"model\":\"SSD\",\"total_gb\":500.0,\"used_gb\":100.0,\"free_gb\":400.0,\"used_percent\":20.0},"
        "\"network\":{\"iface\":\"eth0\",\"rx_kbps\":0.0,\"tx_kbps\":0.0,\"available\":true},"
        "\"io\":{\"ethernet\":\"NIC\",\"wifi\":\"--\",\"graphics\":\"GPU\",\"audio\":\"HD Audio\","
        "\"usb_peripherals\":[\"Keyboard\"]}}";
    put_file(path, body, 0600);
    assert(setenv("TAMLINUX_SYSINFO_OFFLINE", "1", 1) == 0);
    assert(setenv("TAMLINUX_SYSINFO_FIXTURE", path, 1) == 0);
    start();

    atom_widget *window = atom_win_offscreen(PANEL_WIDTH, 720, 120);
    assert(window != NULL && build(window) && open_panel != NULL);
    assert(!strcmp(tam_jtree_str(tam_jtree_object_get(stats, "cpu"), "model", ""),
        "Test CPU"));

    const char *minimal =
        "{\"system\":{\"vendor\":\"\",\"product\":\"\",\"board\":\"--\","
        "\"bios_version\":\"--\",\"bios_date\":\"--\",\"ec_version\":\"--\","
        "\"chassis\":\"Desktop (x86_64)\",\"kernel\":\"Linux 7.3\",\"uptime\":\"0h 5m\"},"
        "\"cpu\":{\"model\":\"Generic CPU\",\"topology\":\"4C / 4T\",\"usage_percent\":92,"
        "\"load_avg\":\"1.0, 0.8, 0.5\",\"governor\":\"powersave\",\"cache\":\"--\","
        "\"avg_freq_mhz\":null,\"min_limit_mhz\":400,\"max_limit_mhz\":null,"
        "\"power_profile\":\"power-saver\",\"temp_c\":null},"
        "\"gpu\":{\"model\":\"Integrated Graphics\",\"power_w\":null,\"clock_mhz\":null,\"voltage_v\":null},"
        "\"temperatures\":{\"cpu\":85,\"gpu\":null,\"nvme\":null,\"wifi\":null,\"lan1\":null,\"lan2\":null},"
        "\"memory\":{\"total_gb\":16.0,\"used_gb\":4.0,\"avail_gb\":12.0,\"used_percent\":25.0,"
        "\"swap_total_gb\":0.0,\"swap_used_gb\":0.0,\"swap_used_percent\":0.0},"
        "\"storage\":{\"model\":\"System Drive\",\"total_gb\":100.0,\"used_gb\":20.0,\"free_gb\":80.0,\"used_percent\":20.0},"
        "\"network\":{\"iface\":null,\"rx_kbps\":null,\"tx_kbps\":null,\"available\":false},"
        "\"io\":{\"ethernet\":\"--\",\"wifi\":\"--\",\"graphics\":\"Integrated Graphics\",\"audio\":\"HD Audio\","
        "\"usb_peripherals\":[]}}";
    put_file(path, minimal, 0600);
    action("refresh");
    assert(!strcmp(tam_jtree_str(tam_jtree_object_get(stats, "cpu"), "model", ""),
        "Generic CPU"));

    atom_del(window);
    assert(open_panel == NULL && power == NULL);
    stop();
}

int main(void)
{
    char pattern[] = "/tmp/tam-lets-sysinfo-XXXXXX";
    assert(mkdtemp(pattern));
    assert(atom_init() == 0);
    test_readings();
    test_probe(pattern);
    test_panel(pattern);
    const int top = open("/tmp", O_DIRECTORY | O_RDONLY);
    assert(top >= 0 && tam_fs_remove_tree(top, strrchr(pattern, '/') + 1) == 0);
    close(top);
    puts("sysinfo: ok");
    return 0;
}
