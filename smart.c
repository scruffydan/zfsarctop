// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Compare complete decimal fields as text so 128-bit counters keep every digit.
static const char *decimal(char *value, const char *max) {
	size_t n = strspn(value, "0123456789"), width = strlen(max);
	if (!n || value[n + strspn(value + n, " \t\r")] || n > width ||
	    (n == width && strncmp(value, max, n) > 0))
		return "-";
	value[n] = '\0';
	return value;
}

static bool read_nvme(const char *controller, char *out, size_t size) {
	char *raw = command(PROBE("/sbin/nvmecontrol", "logpage", "-p", "2", (char *)controller));
	if (!raw && errno == EINTR)
		return false;
	bool timed_out = !raw && errno == ETIMEDOUT;
	const char *wear = "-", *spare = "-", *errors = "-";
	char temp[32] = "-", *text = raw, *line;
	while ((line = strsep(&text, "\n"))) {
		// Keep leading spaces in keys to exclude indented warning flags.
		char *key = strsep(&line, ":");
		if (!line)
			continue;
		line += strspn(line, " \t");
		if (!strcmp(key, "Temperature")) {
			double celsius;
			int end = 0;
			sscanf(line, "%*5[0-9] K, %lf C%n", &celsius, &end);
			if (end && strchr(", \t\r", line[end]) &&
			    celsius >= -273.15 && celsius <= UINT16_MAX - 273.15)
				snprintf(temp, sizeof(temp), "%.1f C", celsius);
		} else if (!strcmp(key, "Percentage used"))
			wear = decimal(line, "255");
		else if (!strcmp(key, "Available spare"))
			spare = decimal(line, "255");
		else if (!strcmp(key, "Media errors"))
			errors = decimal(line, "340282366920938463463374607431768211455");
	}
	if (timed_out)
		snprintf(out, size, "%s  SMART probe timed out", controller);
	else if (!strcmp(temp, "-") && *wear == '-' && *spare == '-' && *errors == '-')
		snprintf(out, size, "%s  SMART unavailable (check device and permissions)", controller);
	else
		snprintf(out, size, "%s  %s   Wear %s%s   Spare %s%s   Media errors %s",
		    controller, temp, wear, *wear == '-' ? "" : "%", spare, *spare == '-' ? "" : "%", errors);
	free(raw);
	return true;
}

// Request the traditional table so RAW_VALUE follows the same nine columns.
// ATA attributes are vendor-specific. Only use recognized names and values.
static bool read_ata(struct cache_device *d) {
	char path[sizeof(d->disk) + 5];
	snprintf(path, sizeof(path), "/dev/%s", d->disk);
	int code = 0;
	char *raw = command_status(PROBE("/usr/local/sbin/smartctl", "-H", "-A", "-f", "old", path), &code);
	if (!raw) {
		if (errno == EINTR)
			return false;
		if (errno == ENOENT)
			strcpy(d->smart, d->disk[0] == 'a' ? "Install smartmontools for SATA health" :
			    "Install smartmontools for drive health");
		else
			strcpy(d->smart, errno == ETIMEDOUT ? "SMART probe timed out" :
			    "SMART unavailable (check permissions)");
		return true;
	}
	char *text = raw, *line, status[9] = "";
	const char *temp = "-", *reallocated = "-";
	while ((line = strsep(&text, "\n"))) {
		if (sscanf(line, "SMART overall-health self-assessment test result: %8s", status) == 1)
			continue;
		char *save;
		strtok_r(line, " \t\r", &save);
		char *name = strtok_r(NULL, " \t\r", &save), *field = name;
		for (int i = 2; i < 10 && field; i++)
			field = strtok_r(NULL, " \t\r", &save);
		uint64_t value;
		if (!number(field, &value))
			continue;
		if (!strcmp(name, "Reallocated_Sector_Ct"))
			reallocated = field;
		else if (value <= 125 && (!strcmp(name, "Temperature_Celsius") ||
		    (*temp == '-' && !strcmp(name, "Airflow_Temperature_Cel"))))
			temp = field;
	}
	// A failing drive can return useful data with a nonzero exit status.
	bool failed = (code & 8) || !strcmp(status, "FAILED") || !strcmp(status, "FAILED!");
	const char *health = failed ? "FAILED" : !strcmp(status, "PASSED") ? "PASSED" : NULL;
	if (!health && *temp == '-' && *reallocated == '-' && !(code & 0xf0))
		strcpy(d->smart, code ? "SMART unavailable (check device and permissions)" :
		    "SMART format unsupported");
	else
		snprintf(d->smart, sizeof(d->smart), "SMART %s%s%s   %s%s   Reallocated %s",
		    health ? health : "unknown", code & 0xf0 ? " (warning)" : "",
		    code & 7 ? " (incomplete)" : "", temp, *temp == '-' ? "" : " C", reallocated);
	free(raw);
	return true;
}

static bool unit(const char *name, const char *prefix) {
	size_t n = strlen(prefix);
	return !strncmp(name, prefix, n) && name[n] && !name[n + strspn(name + n, "0123456789")];
}

static bool nvme_disk(const char *name) {
	return unit(name, "nda") || unit(name, "nvd");
}

static bool ata_disk(const char *name) {
	return unit(name, "ada") || unit(name, "da");
}

// In conftxt a provider name is followed by media size, sector size
// and optional named fields. A numeric word can be part of the label.
static bool provider_matches(const char *line, const char *type, const char *name) {
	size_t n = strlen(name);
	if (strncmp(line, name, n) || line[n] != ' ')
		return false;
	int end = 0;
	sscanf(line + n, " %*[0-9]%*[ ]%*[0-9]%n", &end);
	if (!end)
		return false;
	const char *tail = line + n + end;
	if (*tail != ' ')
		return !*tail;
	if (strcmp(type, "LABEL"))
		return isalpha((unsigned char)tail[1]);
	// LABEL has a fixed slice index and offset. Match the entire suffix
	// so numbers within a longer label cannot be mistaken for sizes.
	end = 0;
	sscanf(tail, " i %*[0-9] o %*[0-9] %n", &end);
	return end && !tail[end];
}

// GEOM lists each disk followed by its descendants. Never pick one of
// several roots for a provider shared by multiple disks.
static void map_disks(struct snapshot *s, char *text) {
	char *line, *root = NULL;
	while ((line = strsep(&text, "\n"))) {
		char *save, *level = strtok_r(line, " \t", &save);
		char *type = strtok_r(NULL, " \t", &save);
		uint64_t depth;
		if (!type || !number(level, &depth)) {
			root = NULL;
			continue;
		}
		if (!depth) {
			root = !strcmp(type, "DISK") ? strtok_r(NULL, " \t", &save) : NULL;
			if (root && strlen(root) >= sizeof(s->devices->disk))
				root = NULL;
		}
		for (size_t i = 0; i < s->ndevices; i++) {
			struct cache_device *d = &s->devices[i];
			if (!depth && root && !strcmp(root, d->name))
				strcpy(d->disk, root);
			else if (depth && save && provider_matches(save, type, d->name))
				strcpy(d->disk, !root || (*d->disk && strcmp(d->disk, root)) ? "?" : root);
		}
	}
}

// Resolve the namespace through the disk, never by matching unit numbers.
static bool find_controller(struct cache_device *d) {
	char *raw = command(PROBE("/sbin/nvmecontrol", "nsid", d->disk));
	if (!raw) {
		if (errno == EINTR)
			return false;
		strcpy(d->smart, errno == ETIMEDOUT ? "NVMe controller probe timed out" :
		    "NVMe controller unavailable (check permissions)");
		return true;
	}
	// nsid prints the controller and decimal namespace ID separated by a tab.
	char *id = raw, *name = strsep(&id, "\t");
	uint64_t nsid;
	if (id)
		id[strcspn(id, "\n")] = '\0';
	if (!strncmp(name, "/dev/", 5))
		name += 5;
	if (number(id, &nsid) && nsid && nsid <= UINT32_MAX &&
	    unit(name, "nvme") && strlen(name) < sizeof(d->controller))
		strcpy(d->controller, name);
	else
		strcpy(d->smart, "NVMe controller unavailable");
	free(raw);
	return true;
}

// Partitions can share a disk and NVMe namespaces can share a controller.
static bool read_device(struct cache_device *first, struct cache_device *d) {
	for (struct cache_device *prev = first; prev < d; prev++)
		if (!strcmp(prev->disk, d->disk)) {
			strcpy(d->smart, prev->smart);
			return true;
		}
	if (ata_disk(d->disk))
		return read_ata(d);
	if (!nvme_disk(d->disk)) {
		strcpy(d->smart, !*d->disk || !strcmp(d->disk, "?") ?
		    "Backing disk unknown" : "SMART unsupported");
		return true;
	}
	if (!find_controller(d))
		return false;
	if (!*d->controller)
		return true;
	for (struct cache_device *prev = first; prev < d; prev++)
		if (!strcmp(prev->controller, d->controller)) {
			strcpy(d->smart, prev->smart);
			return true;
		}
	return read_nvme(d->controller, d->smart, sizeof(d->smart));
}

bool sample_smart(struct collector *c) {
	struct snapshot *s = &c->data;
	if (c->nvme)
		return read_nvme(c->nvme, s->smart, sizeof(s->smart));

	bool need_geom = false;
	for (size_t i = 0; i < s->ndevices; i++) {
		struct cache_device *d = &s->devices[i];
		d->controller[0] = d->disk[0] = '\0';
		if ((nvme_disk(d->name) || ata_disk(d->name)) && strlen(d->name) < sizeof(d->disk))
			strcpy(d->disk, d->name);
		else
			need_geom = true;
	}
	if (need_geom) {
		char *raw = command(PROBE("/sbin/sysctl", "-n", "kern.geom.conftxt"));
		if (!raw && errno == EINTR)
			return false;
		map_disks(s, raw);
		free(raw);
	}

	for (size_t i = 0; i < s->ndevices; i++)
		if (!read_device(s->devices, &s->devices[i]))
			return false;
	return true;
}
