#define RA_LOG_PREFIX "RA_BADGES"
#include "ra_log.h"

#include "ra_badges.h"
#include "ra_offline.h"
#include "ra_util.h"
#include "http.h"
#include "defines.h"
#include "api.h"
#include "sdl.h"
#include "notification.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <errno.h>
#include <unistd.h>

extern char** environ;

/*****************************************************************************
 * Constants
 *****************************************************************************/

#define RA_BADGE_BASE_URL "https://media.retroachievements.org/Badge/"
#define MAX_BADGE_NAME 32
#define MAX_CACHED_BADGES 2048
#define MAX_CONCURRENT_DOWNLOADS 2
#define MAX_CONSECUTIVE_FAILURES 3
#define PREFETCH_BATCH_SIZE 8
#define PREFETCH_BATCH_YIELD_MS 250
#define PREFETCH_BOOT_GRACE_MS 2000
#define PREFETCH_GRACE_POLL_MS 200
#define PREFETCH_NICE_DELTA 19
#define PREFETCH_CURL_RATE_LIMIT "128K"
#define IOPRIO_WHO_PROCESS_ID 1
#define IOPRIO_CLASS_IDLE_SHIFT 13
#define IOPRIO_CLASS_IDLE_VAL (3 << IOPRIO_CLASS_IDLE_SHIFT)
#define NOTIFICATION_TIMEOUT_MS 15000

/*****************************************************************************
 * Badge cache entry
 *****************************************************************************/

typedef struct {
	char badge_name[MAX_BADGE_NAME];
	bool locked;
	bool disk_checked;
	RA_BadgeState state;
	SDL_Surface* surface;
	SDL_Surface* surface_scaled;  // Pre-scaled for notifications
} BadgeCacheEntry;

/*****************************************************************************
 * Download queue entry
 *****************************************************************************/

typedef struct {
	char badge_name[MAX_BADGE_NAME];
	bool locked;
} QueuedDownload;

/*****************************************************************************
 * Static state
 *****************************************************************************/

static BadgeCacheEntry badge_cache[MAX_CACHED_BADGES];
static int badge_cache_count = 0;
static SDL_mutex* badge_mutex = NULL;
static int pending_downloads = 0;
static int consecutive_failures = 0;
static SDL_atomic_t badges_dirty = {0};
static int prefetch_generation = 0;
static pid_t prefetch_curl_pid = 0;
static bool initialized = false;
static uint32_t notification_start_time = 0;

// Download queue for rate limiting
typedef struct {
	QueuedDownload items[MAX_CACHED_BADGES];
	int head;
	int tail;
	int count;
	int active;
} DownloadQueueState;

static DownloadQueueState download_queue = {0};

/*****************************************************************************
 * Internal helpers
 *****************************************************************************/

// Find or create cache entry for a badge
static BadgeCacheEntry* find_or_create_entry(const char* badge_name, bool locked) {
	// Search existing entries
	for (int i = 0; i < badge_cache_count; i++) {
		if (badge_cache[i].locked == locked &&
		    strcmp(badge_cache[i].badge_name, badge_name) == 0) {
			return &badge_cache[i];
		}
	}
	
	// Create new entry if space available
	if (badge_cache_count >= MAX_CACHED_BADGES) {
		RA_LOG_WARN("Cache full, cannot add badge %s\n", badge_name);
		return NULL;
	}
	
	BadgeCacheEntry* entry = &badge_cache[badge_cache_count++];
	memset(entry, 0, sizeof(BadgeCacheEntry));
	strncpy(entry->badge_name, badge_name, MAX_BADGE_NAME - 1);
	entry->locked = locked;
	entry->state = RA_BADGE_STATE_UNKNOWN;
	
	return entry;
}

// Create cache directory if it doesn't exist
static void ensure_cache_dir(void) {
	ra_mkdirs(RA_BADGE_CACHE_DIR);
}

// Check if cache file exists
static bool cache_file_exists(const char* path) {
	struct stat st;
	return stat(path, &st) == 0 && st.st_size > 0;
}

// Save HTTP response data to cache file
static bool save_to_cache(const char* path, const char* data, size_t size) {
	FILE* f = fopen(path, "wb");
	if (!f) {
		RA_LOG_ERROR("Failed to open cache file for writing: %s\n", path);
		return false;
	}
	
	size_t written = fwrite(data, 1, size, f);
	fclose(f);
	
	if (written != size) {
		RA_LOG_ERROR("Failed to write cache file: %s\n", path);
		unlink(path);
		return false;
	}
	
	return true;
}

// Load badge image from cache
static SDL_Surface* load_from_cache(const char* path) {
	SDL_Surface* surface = IMG_Load(path);
	if (!surface) {
		RA_LOG_WARN("Failed to load badge image: %s - %s\n", path, IMG_GetError());
		return NULL;
	}
	return surface;
}

// Scale a surface to target size using SDL_BlitScaled for proper format handling
static SDL_Surface* scale_surface(SDL_Surface* src, int target_size) {
	if (!src) return NULL;
	
	// Calculate scale factor to fit in target_size x target_size
	float scale_x = (float)target_size / src->w;
	float scale_y = (float)target_size / src->h;
	float scale = (scale_x < scale_y) ? scale_x : scale_y;
	
	int new_w = (int)(src->w * scale);
	int new_h = (int)(src->h * scale);
	
	// Create scaled surface with alpha support
	SDL_Surface* scaled = SDL_CreateRGBSurfaceWithFormat(
		0, new_w, new_h, 32, SDL_PIXELFORMAT_RGBA32
	);
	if (!scaled) {
		return NULL;
	}
	
	// Clear to transparent
	SDL_FillRect(scaled, NULL, 0);
	
	// Use SDL_BlitScaled which handles pixel format conversion properly
	SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
	SDL_Rect dst_rect = {0, 0, new_w, new_h};
	SDL_BlitScaled(src, NULL, scaled, &dst_rect);
	
	return scaled;
}

/*****************************************************************************
 * Download callback
 *****************************************************************************/

typedef struct {
	char badge_name[MAX_BADGE_NAME];
	bool locked;
	char cache_path[MAX_PATH];
} DownloadContext;

// Forward declarations
static void process_download_queue(void);
static void badge_download_callback(HTTP_Response* response, void* userdata);

// Drain any queued (not yet active) downloads and reset their state so they
// can be retried later once connectivity returns (must hold mutex).
static void drain_download_queue_locked(void) {
	while (download_queue.count > 0) {
		QueuedDownload* item = &download_queue.items[download_queue.head];
		download_queue.head = (download_queue.head + 1) % MAX_CACHED_BADGES;
		download_queue.count--;

		for (int i = 0; i < badge_cache_count; i++) {
			if (badge_cache[i].locked == item->locked &&
			    strcmp(badge_cache[i].badge_name, item->badge_name) == 0) {
				if (badge_cache[i].state == RA_BADGE_STATE_QUEUED) {
					badge_cache[i].state = RA_BADGE_STATE_UNKNOWN;
				}
				break;
			}
		}
	}
	if (pending_downloads == 0) {
		Notification_hideProgressIndicator();
	}
}

// Queue a download for later processing (must hold mutex)
static bool queue_download(const char* badge_name, bool locked) {
	if (download_queue.count >= MAX_CACHED_BADGES) {
		RA_LOG_WARN("Download queue full, dropping badge %s\n", badge_name);
		return false;
	}
	
	QueuedDownload* item = &download_queue.items[download_queue.tail];
	strncpy(item->badge_name, badge_name, MAX_BADGE_NAME - 1);
	item->badge_name[MAX_BADGE_NAME - 1] = '\0';
	item->locked = locked;
	
	download_queue.tail = (download_queue.tail + 1) % MAX_CACHED_BADGES;
	download_queue.count++;
	return true;
}

// Dequeue and start a download (must hold mutex)
static bool dequeue_and_start_download(void) {
	if (download_queue.count == 0) return false;

	if (RA_Offline_isOffline()) {
		drain_download_queue_locked();
		return false;
	}
	
	QueuedDownload* item = &download_queue.items[download_queue.head];
	download_queue.head = (download_queue.head + 1) % MAX_CACHED_BADGES;
	download_queue.count--;
	
	// Get entry and check if still needs download
	BadgeCacheEntry* entry = find_or_create_entry(item->badge_name, item->locked);
	if (!entry) return false;
	
	// Skip if already cached or active (might have been updated while queued)
	if (entry->state == RA_BADGE_STATE_CACHED ||
	    entry->state == RA_BADGE_STATE_DOWNLOADING) {
		return false;
	}
	
	// Build URL and cache path
	char url[512];
	char cache_path[MAX_PATH];
	RA_Badges_getUrl(item->badge_name, item->locked, url, sizeof(url));
	RA_Badges_getCachePath(item->badge_name, item->locked, cache_path, sizeof(cache_path));
	
	// Check if already cached on disk
	if (cache_file_exists(cache_path)) {
		entry->state = RA_BADGE_STATE_CACHED;
		return false;
	}
	
	// Start download
	DownloadContext* ctx = (DownloadContext*)malloc(sizeof(DownloadContext));
	if (!ctx) {
		entry->state = RA_BADGE_STATE_UNKNOWN;
		return false;
	}
	
	strncpy(ctx->badge_name, item->badge_name, MAX_BADGE_NAME - 1);
	ctx->badge_name[MAX_BADGE_NAME - 1] = '\0';
	ctx->locked = item->locked;
	strncpy(ctx->cache_path, cache_path, MAX_PATH - 1);
	ctx->cache_path[MAX_PATH - 1] = '\0';
	
	entry->state = RA_BADGE_STATE_DOWNLOADING;
	download_queue.active++;
	pending_downloads++;
	
	HTTP_getAsync(url, badge_download_callback, ctx);
	return true;
}

// Process queued downloads up to the concurrency limit (must hold mutex)
static void process_download_queue(void) {
	if (RA_Offline_isOffline()) {
		drain_download_queue_locked();
		return;
	}
	while (download_queue.active < MAX_CONCURRENT_DOWNLOADS && download_queue.count > 0) {
		if (!dequeue_and_start_download()) {
			// Item was skipped (already cached or offline), try next
			continue;
		}
	}
}

static void badge_download_callback(HTTP_Response* response, void* userdata) {
	DownloadContext* ctx = (DownloadContext*)userdata;
	
	bool success = false;
	
	if (response && response->data && response->http_status == 200 && !response->error) {
		success = save_to_cache(ctx->cache_path, response->data, response->size);
		if (!success) {
			RA_LOG_WARN("Failed to save badge %s%s to cache\n",
			          ctx->badge_name, ctx->locked ? "_lock" : "");
		}
	} else {
		RA_LOG_WARN("Failed to download badge %s%s: %s\n",
		          ctx->badge_name, ctx->locked ? "_lock" : "",
		          response && response->error ? response->error : "HTTP error");
	}
	
	// Decode the image and pre-scale it here on the worker thread so the main
	// thread never has to do IMG_Load or scale_surface at achievement-trigger time.
	SDL_Surface* surface = NULL;
	SDL_Surface* surface_scaled = NULL;
	if (success) {
		surface = load_from_cache(ctx->cache_path);
		if (surface) {
			surface_scaled = scale_surface(surface, RA_BADGE_NOTIFY_SIZE);
		}
	}
	
	// Hold mutex only long enough to update the cache entry state + surfaces
	if (badge_mutex) SDL_LockMutex(badge_mutex);
	
	download_queue.active--;
	if (download_queue.active < 0) download_queue.active = 0;
	
	pending_downloads--;
	if (pending_downloads < 0) pending_downloads = 0;
	
	BadgeCacheEntry* entry = find_or_create_entry(ctx->badge_name, ctx->locked);
	if (entry) {
		entry->state = success ? RA_BADGE_STATE_CACHED : RA_BADGE_STATE_FAILED;
		if (surface) {
			// Free any previously-loaded surfaces (shouldn't happen, but be safe)
			if (entry->surface) SDL_FreeSurface(entry->surface);
			if (entry->surface_scaled) SDL_FreeSurface(entry->surface_scaled);
			entry->surface        = surface;
			entry->surface_scaled = surface_scaled;
		}
	} else {
		// Entry couldn't be created — discard decoded surfaces
		if (surface)        SDL_FreeSurface(surface);
		if (surface_scaled) SDL_FreeSurface(surface_scaled);
	}
	
	if (success) {
		consecutive_failures = 0;
		SDL_AtomicSet(&badges_dirty, 1);
	} else {
		consecutive_failures++;
	}

	if (RA_Offline_isOffline() || consecutive_failures >= MAX_CONSECUTIVE_FAILURES) {
		if (download_queue.count > 0) {
			RA_LOG_WARN("Aborting %d remaining badge download(s) (%s)\n",
			            download_queue.count,
			            RA_Offline_isOffline() ? "offline" : "consecutive failures");
			drain_download_queue_locked();
		}
	} else {
		// Start next queued download(s)
		process_download_queue();
	}
	
	// Check if we should hide the notification
	// Hide when all downloads complete, or when notification timeout is reached
	uint32_t elapsed = SDL_GetTicks() - notification_start_time;
	if (pending_downloads == 0 && download_queue.count == 0) {
		Notification_hideProgressIndicator();
	} else if (elapsed >= NOTIFICATION_TIMEOUT_MS) {
		// Force hide after notification timeout elapses, even if downloads aren't complete
		Notification_hideProgressIndicator();
	}
	
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
	
	if (response) {
		HTTP_freeResponse(response);
	}
	free(ctx);
}

// Request a badge download - queues if at concurrency limit
static void start_download(const char* badge_name, bool locked) {
	if (!initialized) return;
	
	BadgeCacheEntry* entry = find_or_create_entry(badge_name, locked);
	if (!entry) return;
	
	// Check if already queued, downloading, or cached
	if (entry->state == RA_BADGE_STATE_QUEUED ||
	    entry->state == RA_BADGE_STATE_DOWNLOADING ||
	    entry->state == RA_BADGE_STATE_CACHED) {
		return;
	}
	
	// Check if already cached on disk (works offline too)
	char cache_path[MAX_PATH];
	RA_Badges_getCachePath(badge_name, locked, cache_path, sizeof(cache_path));
	if (cache_file_exists(cache_path)) {
		entry->state = RA_BADGE_STATE_CACHED;
		return;
	}

	// Never start network downloads while offline
	if (RA_Offline_isOffline()) {
		return;
	}
	
	// Queue the download and mark as queued to avoid duplicate enqueues
	if (queue_download(badge_name, locked)) {
		entry->state = RA_BADGE_STATE_QUEUED;
	}
}

/*****************************************************************************
 * Public API
 *****************************************************************************/

static bool is_safe_badge_name(const char* name) {
	if (!name || !name[0]) return false;
	for (const char* p = name; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (!(isalnum(c) || c == '_' || c == '-')) {
			return false;
		}
	}
	return true;
}

// Cancel any active or pending background prefetch thread (must hold mutex).
static void cancel_prefetch_locked(void) {
	prefetch_generation++;
	if (prefetch_curl_pid > 0) {
		kill(prefetch_curl_pid, SIGTERM);
	}
}

typedef struct {
	int generation;
	size_t count;
	char (*names)[MAX_BADGE_NAME];
} PrefetchJob;

static bool prefetch_is_cancelled(int gen) {
	if (RA_Offline_isOffline()) return true;
	bool cancelled = false;
	if (badge_mutex) SDL_LockMutex(badge_mutex);
	cancelled = (!initialized || prefetch_generation != gen);
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
	return cancelled;
}

static bool write_curl_cfg_escaped(FILE* f, const char* str) {
	for (const char* p = str; *p; p++) {
		if (*p == '\n' || *p == '\r') return false;
		if (*p == '"' || *p == '\\') {
			if (fputc('\\', f) == EOF) return false;
		}
		if (fputc(*p, f) == EOF) return false;
	}
	return true;
}

static size_t run_prefetch_curl_batch(const char (*batch_names)[MAX_BADGE_NAME],
                                      size_t batch_count, int gen,
                                      int* io_consec_failures) {
	char cfg_path[128];
	snprintf(cfg_path, sizeof(cfg_path), "/tmp/ra_badge_prefetch_%d_%d.cfg",
	         (int)getpid(), gen);

	FILE* cfg = fopen(cfg_path, "wb");
	if (!cfg) return 0;

	char tmp_paths[PREFETCH_BATCH_SIZE][MAX_PATH + 8];
	char dest_paths[PREFETCH_BATCH_SIZE][MAX_PATH];
	size_t valid_count = 0;
	size_t valid_idx[PREFETCH_BATCH_SIZE];

	for (size_t i = 0; i < batch_count && valid_count < PREFETCH_BATCH_SIZE; i++) {
		char url[512];
		RA_Badges_getUrl(batch_names[i], false, url, sizeof(url));
		RA_Badges_getCachePath(batch_names[i], false, dest_paths[valid_count],
		                       sizeof(dest_paths[valid_count]));
		int tn = snprintf(tmp_paths[valid_count], sizeof(tmp_paths[valid_count]),
		                  "%s.tmp", dest_paths[valid_count]);
		if (tn < 0 || (size_t)tn >= sizeof(tmp_paths[valid_count])) continue;

		if (fputs("url = \"", cfg) == EOF ||
		    !write_curl_cfg_escaped(cfg, url) ||
		    fputs("\"\noutput = \"", cfg) == EOF ||
		    !write_curl_cfg_escaped(cfg, tmp_paths[valid_count]) ||
		    fputs("\"\n", cfg) == EOF) {
			break;
		}
		valid_idx[valid_count] = i;
		valid_count++;
	}
	fclose(cfg);

	if (valid_count == 0) {
		unlink(cfg_path);
		return 0;
	}

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		unlink(cfg_path);
		return 0;
	}

	char user_agent[256];
	HTTP_getUserAgent(user_agent, sizeof(user_agent));

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
	posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addclose(&actions, pipefd[0]);
	posix_spawn_file_actions_addclose(&actions, pipefd[1]);

	char* argv[] = {
		"curl",
		"--silent",
		"--insecure",
		"--location",
		"--fail",
		"--limit-rate", PREFETCH_CURL_RATE_LIMIT,
		"--connect-timeout", "10",
		"--max-time", "30",
		"-A", user_agent,
		"--write-out", "%{http_code}\t%{exitcode}\n",
		"--config", cfg_path,
		NULL
	};

	pid_t child_pid = 0;
	int spawn_rc = posix_spawnp(&child_pid, "curl", &actions, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&actions);
	close(pipefd[1]);

	if (spawn_rc != 0) {
		close(pipefd[0]);
		unlink(cfg_path);
		for (size_t i = 0; i < valid_count; i++) {
			unlink(tmp_paths[i]);
		}
		return 0;
	}

	if (badge_mutex) SDL_LockMutex(badge_mutex);
	if (!initialized || prefetch_generation != gen) {
		kill(child_pid, SIGTERM);
	} else {
		prefetch_curl_pid = child_pid;
	}
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);

	FILE* out_fp = fdopen(pipefd[0], "r");
	int http_codes[PREFETCH_BATCH_SIZE];
	int exit_codes[PREFETCH_BATCH_SIZE];
	for (size_t i = 0; i < valid_count; i++) {
		http_codes[i] = -1;
		exit_codes[i] = -1;
	}

	if (out_fp) {
		char line[128];
		size_t line_idx = 0;
		while (line_idx < valid_count && fgets(line, sizeof(line), out_fp)) {
			int hc = -1;
			int ec = -1;
			if (sscanf(line, "%d\t%d", &hc, &ec) == 2) {
				http_codes[line_idx] = hc;
				exit_codes[line_idx] = ec;
			}
			line_idx++;
		}
		fclose(out_fp);
	} else {
		close(pipefd[0]);
	}

	if (badge_mutex) SDL_LockMutex(badge_mutex);
	if (prefetch_curl_pid == child_pid) {
		prefetch_curl_pid = 0;
	}
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);

	int status = 0;
	while (waitpid(child_pid, &status, 0) == -1 && errno == EINTR) {}
	unlink(cfg_path);

	size_t succeeded = 0;
	for (size_t i = 0; i < valid_count; i++) {
		struct stat st;
		bool ok = (http_codes[i] == 200 && exit_codes[i] == 0 &&
		           stat(tmp_paths[i], &st) == 0 && st.st_size > 0 &&
		           rename(tmp_paths[i], dest_paths[i]) == 0);
		if (ok) {
			succeeded++;
			*io_consec_failures = 0;
			if (badge_mutex) SDL_LockMutex(badge_mutex);
			if (initialized && prefetch_generation == gen) {
				BadgeCacheEntry* entry = find_or_create_entry(batch_names[valid_idx[i]], false);
				if (entry) {
					entry->disk_checked = true;
					entry->state = RA_BADGE_STATE_CACHED;
				}
			}
			if (badge_mutex) SDL_UnlockMutex(badge_mutex);
		} else {
			unlink(tmp_paths[i]);
			(*io_consec_failures)++;
		}
	}

	if (succeeded > 0) {
		SDL_AtomicSet(&badges_dirty, 1);
	}
	return succeeded;
}

typedef struct {
	char** names;
	size_t count;
	size_t cap;
} DiskBadgeSet;

static int cmp_str_ptr(const void* a, const void* b) {
	const char* sa = *(const char* const*)a;
	const char* sb = *(const char* const*)b;
	return strcmp(sa, sb);
}

static void disk_badge_set_load(DiskBadgeSet* set) {
	memset(set, 0, sizeof(*set));
	DIR* dir = opendir(RA_BADGE_CACHE_DIR);
	if (!dir) return;

	struct dirent* ent;
	while ((ent = readdir(dir)) != NULL) {
		if (ent->d_name[0] == '.') continue;
		size_t nlen = strlen(ent->d_name);
		if (nlen <= 4 || strcmp(ent->d_name + nlen - 4, ".png") != 0) continue;
		if (set->count == set->cap) {
			size_t next_cap = set->cap ? (set->cap * 2) : 256;
			char** grown = (char**)realloc(set->names, next_cap * sizeof(char*));
			if (!grown) break;
			set->names = grown;
			set->cap = next_cap;
		}
		char* copy = strdup(ent->d_name);
		if (!copy) break;
		set->names[set->count++] = copy;
	}
	closedir(dir);

	if (set->count > 1) {
		qsort(set->names, set->count, sizeof(char*), cmp_str_ptr);
	}
}

static bool disk_badge_set_contains(const DiskBadgeSet* set, const char* badge_name) {
	if (set->count == 0) return false;
	char filename[MAX_BADGE_NAME + 8];
	snprintf(filename, sizeof(filename), "%s.png", badge_name);
	const char* key = filename;
	return bsearch(&key, set->names, set->count, sizeof(char*), cmp_str_ptr) != NULL;
}

static void disk_badge_set_free(DiskBadgeSet* set) {
	for (size_t i = 0; i < set->count; i++) {
		free(set->names[i]);
	}
	free(set->names);
	memset(set, 0, sizeof(*set));
}

static int badge_prefetch_thread(void* data) {
	PrefetchJob* job = (PrefetchJob*)data;
	int gen = job->generation;

	// Run at lowest CPU priority and idle-only I/O priority (inherited by curl)
	// so SD card reads and emulation frames always take precedence.
	if (nice(PREFETCH_NICE_DELTA) == -1) {
		// Non-fatal if nice fails
	}
#ifdef SYS_ioprio_set
	(void)syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS_ID, 0, IOPRIO_CLASS_IDLE_VAL);
#endif

	// Let ROM boot and title screen settle before touching SD I/O
	for (int waited = 0; waited < PREFETCH_BOOT_GRACE_MS; waited += PREFETCH_GRACE_POLL_MS) {
		if (prefetch_is_cancelled(gen)) {
			free(job->names);
			free(job);
			return 0;
		}
		SDL_Delay(PREFETCH_GRACE_POLL_MS);
	}

	// Single readdir() snapshot avoids O(N^2) per-badge stat() scans on exFAT
	DiskBadgeSet on_disk;
	disk_badge_set_load(&on_disk);

	char batch[PREFETCH_BATCH_SIZE][MAX_BADGE_NAME];
	size_t batch_count = 0;
	size_t total_downloaded = 0;
	int consec_failures = 0;

	for (size_t i = 0; i < job->count; i++) {
		if (prefetch_is_cancelled(gen)) break;

		const char* name = job->names[i];
		if (!is_safe_badge_name(name)) continue;
		if (disk_badge_set_contains(&on_disk, name)) continue;

		strncpy(batch[batch_count], name, MAX_BADGE_NAME - 1);
		batch[batch_count][MAX_BADGE_NAME - 1] = '\0';
		batch_count++;

		if (batch_count == PREFETCH_BATCH_SIZE) {
			total_downloaded += run_prefetch_curl_batch(batch, batch_count, gen, &consec_failures);
			batch_count = 0;
			if (consec_failures >= MAX_CONSECUTIVE_FAILURES || prefetch_is_cancelled(gen)) {
				break;
			}
			SDL_Delay(PREFETCH_BATCH_YIELD_MS);
		}
	}

	if (batch_count > 0 && consec_failures < MAX_CONSECUTIVE_FAILURES && !prefetch_is_cancelled(gen)) {
		total_downloaded += run_prefetch_curl_batch(batch, batch_count, gen, &consec_failures);
	}

	if (total_downloaded > 0) {
		RA_LOG_DEBUG("Background badge prefetch cached %zu unlocked badge(s)\n", total_downloaded);
	} else if (consec_failures >= MAX_CONSECUTIVE_FAILURES) {
		RA_LOG_WARN("Background badge prefetch aborted after %d consecutive failures\n", consec_failures);
	}

	disk_badge_set_free(&on_disk);
	free(job->names);
	free(job);
	return 0;
}

void RA_Badges_init(void) {
	if (initialized) return;
	
	badge_mutex = SDL_CreateMutex();
	badge_cache_count = 0;
	pending_downloads = 0;
	consecutive_failures = 0;
	prefetch_generation = 0;
	prefetch_curl_pid = 0;
	SDL_AtomicSet(&badges_dirty, 0);
	download_queue.head = 0;
	download_queue.tail = 0;
	download_queue.count = 0;
	download_queue.active = 0;
	memset(badge_cache, 0, sizeof(badge_cache));
	
	ensure_cache_dir();
	
	initialized = true;
}

void RA_Badges_quit(void) {
	if (!initialized) return;
	
	RA_Badges_clearMemory();
	
	if (badge_mutex) {
		SDL_DestroyMutex(badge_mutex);
		badge_mutex = NULL;
	}
	
	initialized = false;
}

void RA_Badges_clearMemory(void) {
	if (!initialized) return;
	
	if (badge_mutex) SDL_LockMutex(badge_mutex);

	cancel_prefetch_locked();
	drain_download_queue_locked();
	consecutive_failures = 0;
	SDL_AtomicSet(&badges_dirty, 0);
	
	for (int i = 0; i < badge_cache_count; i++) {
		if (badge_cache[i].surface) {
			SDL_FreeSurface(badge_cache[i].surface);
			badge_cache[i].surface = NULL;
		}
		if (badge_cache[i].surface_scaled) {
			SDL_FreeSurface(badge_cache[i].surface_scaled);
			badge_cache[i].surface_scaled = NULL;
		}
	}
	badge_cache_count = 0;
	
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
}

void RA_Badges_cancelPending(void) {
	if (!initialized) return;

	if (badge_mutex) SDL_LockMutex(badge_mutex);
	cancel_prefetch_locked();
	drain_download_queue_locked();
	consecutive_failures = 0;
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
}

void RA_Badges_prefetch(const char** badge_names, size_t count) {
	if (!initialized || !badge_names || count == 0 || RA_Offline_isOffline()) return;

	// Copy unique badge names on the caller thread without doing any disk I/O
	// or spawning curl here; the low-priority worker handles everything else.
	PrefetchJob* job = (PrefetchJob*)calloc(1, sizeof(PrefetchJob));
	if (!job) return;
	job->names = (char (*)[MAX_BADGE_NAME])calloc(count, MAX_BADGE_NAME);
	if (!job->names) {
		free(job);
		return;
	}

	size_t unique_count = 0;
	for (size_t i = 0; i < count; i++) {
		if (!badge_names[i] || !badge_names[i][0]) continue;
		bool dup = false;
		for (size_t j = 0; j < unique_count; j++) {
			if (strcmp(job->names[j], badge_names[i]) == 0) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			strncpy(job->names[unique_count], badge_names[i], MAX_BADGE_NAME - 1);
			job->names[unique_count][MAX_BADGE_NAME - 1] = '\0';
			unique_count++;
		}
	}

	if (unique_count == 0) {
		free(job->names);
		free(job);
		return;
	}
	job->count = unique_count;

	if (badge_mutex) SDL_LockMutex(badge_mutex);
	cancel_prefetch_locked();
	job->generation = prefetch_generation;
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);

	SDL_Thread* thread = SDL_CreateThread(badge_prefetch_thread, "RABadgePrefetch", job);
	if (!thread) {
		free(job->names);
		free(job);
		return;
	}
	SDL_DetachThread(thread);
}

void RA_Badges_prefetchOne(const char* badge_name, bool locked) {
	if (!initialized || !badge_name || !badge_name[0]) return;
	
	if (badge_mutex) SDL_LockMutex(badge_mutex);
	start_download(badge_name, locked);
	process_download_queue();
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
}

static SDL_Surface* get_badge_surface(const char* badge_name, bool locked, bool notification_size) {
	if (!initialized || !badge_name || !badge_name[0]) return NULL;
	
	if (badge_mutex) SDL_LockMutex(badge_mutex);
	
	BadgeCacheEntry* entry = find_or_create_entry(badge_name, locked);
	SDL_Surface* result = NULL;
	
	if (entry) {
		if (entry->state == RA_BADGE_STATE_UNKNOWN) {
			if (!entry->disk_checked) {
				char cache_path[MAX_PATH];
				RA_Badges_getCachePath(badge_name, locked, cache_path, sizeof(cache_path));
				entry->disk_checked = true;
				if (cache_file_exists(cache_path)) {
					entry->state = RA_BADGE_STATE_CACHED;
				}
			}
			if (entry->state == RA_BADGE_STATE_UNKNOWN && !RA_Offline_isOffline()) {
				start_download(badge_name, locked);
				process_download_queue();
			}
		}

		if (entry->state == RA_BADGE_STATE_CACHED) {
			bool need_load = notification_size ? (!entry->surface_scaled) : (!entry->surface);
			if (need_load) {
				// Release mutex during disk I/O so we don't stall other threads.
				// Re-check entry after re-acquiring in case another thread raced us.
				char cache_path[MAX_PATH];
				RA_Badges_getCachePath(badge_name, locked, cache_path, sizeof(cache_path));
				if (badge_mutex) SDL_UnlockMutex(badge_mutex);

				SDL_Surface* surface = load_from_cache(cache_path);
				SDL_Surface* surface_scaled = surface
					? scale_surface(surface, RA_BADGE_NOTIFY_SIZE) : NULL;

				if (badge_mutex) SDL_LockMutex(badge_mutex);
				// Re-find entry: cache may have been modified while mutex was dropped
				entry = find_or_create_entry(badge_name, locked);
				if (entry && !entry->surface && !entry->surface_scaled) {
					entry->surface        = surface;
					entry->surface_scaled = surface_scaled;
				} else {
					// Lost the race — discard what we loaded
					if (surface)        SDL_FreeSurface(surface);
					if (surface_scaled) SDL_FreeSurface(surface_scaled);
				}
			}
			result = entry ? (notification_size ? entry->surface_scaled : entry->surface) : NULL;
		}
	}
	
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
	
	return result;
}

SDL_Surface* RA_Badges_get(const char* badge_name, bool locked) {
	return get_badge_surface(badge_name, locked, false);
}

SDL_Surface* RA_Badges_getNotificationSize(const char* badge_name, bool locked) {
	return get_badge_surface(badge_name, locked, true);
}

bool RA_Badges_consumeDirty(void) {
	return SDL_AtomicSet(&badges_dirty, 0) != 0;
}

RA_BadgeState RA_Badges_getState(const char* badge_name, bool locked) {
	if (!initialized || !badge_name || !badge_name[0]) return RA_BADGE_STATE_UNKNOWN;
	
	if (badge_mutex) SDL_LockMutex(badge_mutex);
	
	RA_BadgeState state = RA_BADGE_STATE_UNKNOWN;
	
	for (int i = 0; i < badge_cache_count; i++) {
		if (badge_cache[i].locked == locked &&
		    strcmp(badge_cache[i].badge_name, badge_name) == 0) {
			state = badge_cache[i].state;
			break;
		}
	}
	
	if (badge_mutex) SDL_UnlockMutex(badge_mutex);
	
	return state;
}

void RA_Badges_getCachePath(const char* badge_name, bool locked, char* buffer, size_t buffer_size) {
	if (locked) {
		snprintf(buffer, buffer_size, "%s/%s_lock.png", 
		         RA_BADGE_CACHE_DIR, badge_name);
	} else {
		snprintf(buffer, buffer_size, "%s/%s.png",
		         RA_BADGE_CACHE_DIR, badge_name);
	}
}

void RA_Badges_getUrl(const char* badge_name, bool locked, char* buffer, size_t buffer_size) {
	if (locked) {
		snprintf(buffer, buffer_size, "%s%s_lock.png", RA_BADGE_BASE_URL, badge_name);
	} else {
		snprintf(buffer, buffer_size, "%s%s.png", RA_BADGE_BASE_URL, badge_name);
	}
}
