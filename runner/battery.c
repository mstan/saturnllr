#include "battery.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const uint8_t battery_id[] = {'S', 'A', 'T', 'U', 'R', 'N', 'B', 1};

static bool read_battery(const char *path, SaturnMachine *machine, bool allow_missing)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        if (allow_missing && errno == ENOENT)
            return true;
        perror(path);
        return false;
    }
    SaturnBattery battery;
    uint8_t header[sizeof(battery_id)];
    int rtc_set;
    const bool read = fread(header, 1, sizeof(header), file) == sizeof(header) &&
                      memcmp(header, battery_id, sizeof(header)) == 0 &&
                      (rtc_set = fgetc(file)) >= 0 && rtc_set <= 1 &&
                      fread(battery.rtc, 1, sizeof(battery.rtc), file) == sizeof(battery.rtc) &&
                      fread(battery.settings, 1, sizeof(battery.settings), file) == sizeof(battery.settings) &&
                      fread(battery.backup_ram, 1, sizeof(battery.backup_ram), file) == sizeof(battery.backup_ram) &&
                      fgetc(file) == EOF && !ferror(file);
    fclose(file);
    battery.rtc_set = read && rtc_set != 0;
    if (read && saturn_machine_load_battery(machine, &battery))
        return true;
    fprintf(stderr, "Invalid Saturn battery file %s\n", path);
    return false;
}

bool saturn_battery_read(const char *path, SaturnMachine *machine)
{
    return read_battery(path, machine, true);
}

bool saturn_battery_read_required(const char *path, SaturnMachine *machine)
{
    return read_battery(path, machine, false);
}

static uint8_t bcd(unsigned number)
{
    return (uint8_t)((number / 10 << 4) | (number % 10));
}

bool saturn_battery_seed_host_clock(SaturnMachine *machine)
{
    SaturnBattery battery;
    saturn_machine_get_battery(machine, &battery);
    if (battery.rtc_set)
        return true;

    const time_t now = time(NULL);
    const struct tm *local = now == (time_t)-1 ? NULL : localtime(&now);
    if (!local || local->tm_year < -1900 || local->tm_year > 8099)
        return false;
    const unsigned year = (unsigned)(1900 + local->tm_year);
    battery.rtc[0] = bcd(year / 100);
    battery.rtc[1] = bcd(year % 100);
    battery.rtc[2] = (uint8_t)((local->tm_wday << 4) | (local->tm_mon + 1));
    battery.rtc[3] = bcd((unsigned)local->tm_mday);
    battery.rtc[4] = bcd((unsigned)local->tm_hour);
    battery.rtc[5] = bcd((unsigned)local->tm_min);
    battery.rtc[6] = bcd((unsigned)(local->tm_sec == 60 ? 59 : local->tm_sec));
    return saturn_machine_load_battery(machine, &battery);
}

static bool write_battery(FILE *file, SaturnMachine *machine)
{
    SaturnBattery battery;
    saturn_machine_get_battery(machine, &battery);
    return fwrite(battery_id, 1, sizeof(battery_id), file) == sizeof(battery_id) &&
           fputc(battery.rtc_set, file) != EOF &&
           fwrite(battery.rtc, 1, sizeof(battery.rtc), file) == sizeof(battery.rtc) &&
           fwrite(battery.settings, 1, sizeof(battery.settings), file) == sizeof(battery.settings) &&
           fwrite(battery.backup_ram, 1, sizeof(battery.backup_ram), file) == sizeof(battery.backup_ram);
}

bool saturn_battery_snapshot(const char *path, SaturnMachine *machine)
{
    FILE *file = fopen(path, "wbx");
    if (!file)
        return false;
    const bool written = write_battery(file, machine);
    return fclose(file) == 0 && written;
}

bool saturn_battery_write(const char *path, SaturnMachine *machine)
{
    char temporary[4096];
#ifdef _WIN32
    const unsigned pid = (unsigned)_getpid();
#else
    const unsigned pid = (unsigned)getpid();
#endif
    const int length = snprintf(temporary, sizeof(temporary), "%s.tmp-%u", path, pid);
    if (length < 0 || (size_t)length >= sizeof(temporary)) {
        fprintf(stderr, "Saturn battery file path is too long: %s\n", path);
        return false;
    }
    FILE *file = fopen(temporary, "wbx");
    if (!file) {
        perror(temporary);
        return false;
    }
    const bool written = write_battery(file, machine);
    if (fclose(file) == 0 && written) {
#ifdef _WIN32
        if (MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
#else
        if (rename(temporary, path) == 0)
            return true;
#endif
    }
    fprintf(stderr, "Could not save the Saturn battery file %s\n", path);
    remove(temporary);
    return false;
}
