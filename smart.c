// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void smart_summary(char *out, size_t size, const char *controller, char *text) {
	if (!text && errno == ETIMEDOUT) {
		snprintf(out, size, "%s  SMART probe timed out", controller);
		return;
	}
	char temp[32] = "-";
	char *wear = NULL, *spare = NULL, *errors = NULL, *line;
	while ((line = strsep(&text, "\n"))) {
		// Indented critical warning flags are not measurements.
		char *key = strsep(&line, ":");
		if (!line)
			continue;
		line += strspn(line, " \t");
		if (strcmp(key, "Temperature") == 0) {
			double celsius;
			if (sscanf(line, "%*f K, %lf C", &celsius) == 1)
				snprintf(temp, sizeof(temp), "%.1f C", celsius);
			continue;
		}
		line[strcspn(line, " \t\r")] = '\0';
		if (strcmp(key, "Percentage used") == 0)
			wear = line;
		else if (strcmp(key, "Available spare") == 0)
			spare = line;
		else if (strcmp(key, "Media errors") == 0)
			errors = line;
	}
	if (!strcmp(temp, "-") && !wear && !errors)
		snprintf(out, size,
		    "%s  SMART unavailable (check device and permissions)", controller);
	else
		snprintf(out, size, "%s  %s   Wear %s%s   Spare %s%s   Media errors %s",
		    controller, temp, wear ? wear : "-", wear ? "%" : "",
		    spare ? spare : "-", spare ? "%" : "", errors ? errors : "-");
}

// Request the traditional table so RAW_VALUE follows the same nine columns.
// ATA attributes are vendor-specific. Only use recognized names and values.
static void ata_summary(struct cache_device *d, char *text, int code) {
	const char *health = NULL, *temp = "-", *reallocated = "-";
	char *line;
	while ((line = strsep(&text, "\n"))) {
		const char prefix[] = "SMART overall-health self-assessment test result:";
		if (!strncmp(line, prefix, sizeof(prefix) - 1)) {
			line += sizeof(prefix) - 1;
			line += strspn(line, " \t");
			if (!strncmp(line, "PASSED", 6))
				health = "PASSED";
			else if (!strncmp(line, "FAILED", 6))
				health = "FAILED";
			continue;
		}
		char *save, *field = strtok_r(line, " \t", &save);
		if (!field)
			continue;
		char *name = strtok_r(NULL, " \t", &save);
		if (!name || (strcmp(name, "Temperature_Celsius") && strcmp(name, "Reallocated_Sector_Ct")))
			continue;
		for (int i = 2; i < 10; i++)
			field = strtok_r(NULL, " \t", &save);
		uint64_t value;
		if (!number(field, &value))
			continue;
		if (!strcmp(name, "Reallocated_Sector_Ct"))
			reallocated = field;
		else if (value <= 125)
			temp = field;
	}
	// A failing drive can return useful data with a nonzero exit status.
	if (code & 8)
		health = "FAILED";
	if (!health && !strcmp(temp, "-") && !strcmp(reallocated, "-") && !(code & 0xf0)) {
		strcpy(d->smart, "SMART unavailable (check device and permissions)");
		return;
	}
	snprintf(d->smart, sizeof(d->smart), "SMART %s%s%s   %s%s   Reallocated %s",
	    health ? health : "unknown", code & 0xf0 ? " (warning)" : "",
	    code & 7 ? " (incomplete)" : "", temp, *temp == '-' ? "" : " C", reallocated);
}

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
	ata_summary(d, raw, code);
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

// GEOM lists each disk followed by its descendants, including partitions
// and labels. A provider reached from different roots has no unique disk.
static void map_disks(struct snapshot *s, char *text) {
	char *line, *root = NULL;
	while ((line = strsep(&text, "\n"))) {
		char *save, *level = strtok_r(line, " \t", &save);
		char *type = strtok_r(NULL, " \t", &save);
		char *name = strtok_r(NULL, " \t", &save);
		uint64_t depth;
		if (!name || !number(level, &depth)) {
			root = NULL;
			continue;
		}
		if (!depth)
			root = !strcmp(type, "DISK") && strlen(name) < sizeof(s->devices->disk) ? name : NULL;
		for (size_t i = 0; i < s->ndevices; i++) {
			struct cache_device *d = &s->devices[i];
			if (strcmp(name, d->name))
				continue;
			if (!root || (*d->disk && strcmp(d->disk, root)))
				strcpy(d->disk, "?");
			else
				strcpy(d->disk, root);
		}
	}
}

static bool read_smart(const char *controller, char *out, size_t size) {
	char *raw = command(PROBE("/sbin/nvmecontrol", "logpage", "-p", "2", (char *)controller));
	if (!raw && errno == EINTR)
		return false;
	smart_summary(out, size, controller, raw);
	free(raw);
	return true;
}

// Resolve the namespace through the disk, never by matching unit numbers.
static bool find_controller(struct cache_device *d) {
	char *raw = command(PROBE("/sbin/nvmecontrol", "nsid", d->disk));
	if (!raw && errno == EINTR)
		return false;
	// nsid prints the controller and decimal namespace ID separated by a tab.
	char *id = raw, *name = strsep(&id, "\t");
	uint64_t nsid;
	if (id)
		id[strcspn(id, "\n")] = '\0';
	if (name && !strncmp(name, "/dev/", 5))
		name += 5;
	if (number(id, &nsid) && nsid && nsid <= UINT32_MAX &&
	    unit(name, "nvme") && strlen(name) < sizeof(d->controller))
		strcpy(d->controller, name);
	free(raw);
	return true;
}

bool sample_smart(struct collector *c) {
	struct snapshot *s = &c->data;
	if (c->nvme)
		return read_smart(c->nvme, s->smart, sizeof(s->smart));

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

	for (size_t i = 0; i < s->ndevices; i++) {
		struct cache_device *d = &s->devices[i];
		// Partitions of the same disk share one health reading.
		size_t j = 0;
		while (j < i && strcmp(s->devices[j].disk, d->disk))
			j++;
		if (j < i) {
			strcpy(d->controller, s->devices[j].controller);
			strcpy(d->smart, s->devices[j].smart);
			continue;
		}
		if (ata_disk(d->disk)) {
			if (!read_ata(d))
				return false;
			continue;
		}
		if (!nvme_disk(d->disk)) {
			strcpy(d->smart, !*d->disk || !strcmp(d->disk, "?") ?
			    "Backing disk unknown" : "SMART unsupported");
			continue;
		}
		if (!find_controller(d))
			return false;
		if (!*d->controller) {
			strcpy(d->smart, "NVMe controller unavailable (check permissions)");
			continue;
		}
		j = 0;
		while (j < i && strcmp(s->devices[j].controller, d->controller))
			j++;
		if (j < i)
			strcpy(d->smart, s->devices[j].smart);
		else if (!read_smart(d->controller, d->smart, sizeof(d->smart)))
			return false;
	}
	return true;
}
