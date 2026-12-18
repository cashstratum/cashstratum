/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * A message logged right before exit() must reach the log file. The daemon
 * writes its log from a separate thread, and a refused start (an invalid
 * pooladdress, for instance) logs its reason and exits at once.
 *
 * The log writer takes flock(LOCK_EX) on the log file for every line, so a
 * lock held here on a separate open of the same file stalls it for as long as
 * the test likes. That makes the lost line deterministic instead of a race.
 *
 * Each case forks a child that opens the log, starts the logger threads, logs
 * a marker with LOGEMERG and calls exit(1), as the fatal paths do.
 */
#include "config.h"

#include <sys/file.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Only the logging code is wanted from the daemon. Its entry point and
 * everything only that references are discarded when linking. */
#define main ckpool_main
#include "../src/ckpool.c"
#undef main

static int failures;

static void check(const char *what, const bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static bool file_has(const char *path, const char *needle)
{
	char buf[65536];
	size_t len;
	FILE *fp;

	fp = fopen(path, "r");
	if (!fp)
		return false;
	len = fread(buf, 1, sizeof(buf) - 1, fp);
	fclose(fp);
	buf[len] = '\0';
	return strstr(buf, needle) != NULL;
}

static double now_s(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1e6;
}

static void child_log_and_exit(const char *path, const char *marker)
{
	int devnull = open("/dev/null", O_WRONLY);

	/* The console copy of the line is not under test */
	if (devnull >= 0)
		dup2(devnull, STDERR_FILENO);
	ckpool.logfilename = strdup(path);
	ckpool.loglevel = LOG_NOTICE;
	if (!open_logfile())
		_exit(3);
	launch_logger();
	LOGEMERG("Fatal: %s, refusing to start", marker);
	exit(1);
}

/*
 * Hold the log file lock for hold_ms while the child logs and exits, then
 * release it. Returns the child's exit status and stores how long the child
 * took to exit while the lock was held (or the whole wait if it outlived it).
 */
static int run_case(const char *path, const char *marker, const int hold_ms,
		    double *exit_s)
{
	double start, deadline;
	int lockfd, status = -1;
	bool exited = false;
	pid_t pid;

	unlink(path);
	lockfd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0600);
	if (lockfd < 0 || flock(lockfd, LOCK_EX)) {
		perror("lock log file");
		exit(2);
	}
	fflush(stdout);
	pid = fork();
	if (pid < 0) {
		perror("fork");
		exit(2);
	}
	if (!pid) {
		close(lockfd);
		child_log_and_exit(path, marker);
	}

	start = now_s();
	deadline = start + hold_ms / 1000.0;
	*exit_s = -1;
	while (now_s() < deadline) {
		if (waitpid(pid, &status, WNOHANG) == pid) {
			exited = true;
			*exit_s = now_s() - start;
			break;
		}
		usleep(10000);
	}
	flock(lockfd, LOCK_UN);
	close(lockfd);
	if (!exited) {
		waitpid(pid, &status, 0);
		*exit_s = now_s() - start;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(void)
{
	char dir[] = "/tmp/cs-log-exit-XXXXXX";
	char path[sizeof(dir) + 16];
	double exit_s;
	int rc;

	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 2;
	}
	snprintf(path, sizeof(path), "%s/pool.log", dir);

	/* No contention: the line is there and exit is prompt. */
	rc = run_case(path, "marker-plain", 0, &exit_s);
	check("plain fatal exit keeps its status", rc == 1);
	check("plain fatal exit writes the reason to the log",
	      file_has(path, "marker-plain"));

	/* The writer is held up briefly: exit must wait for it rather than
	 * leave without the line. */
	rc = run_case(path, "marker-stalled", 300, &exit_s);
	check("stalled writer: fatal exit keeps its status", rc == 1);
	check("stalled writer: fatal exit still writes the reason to the log",
	      file_has(path, "marker-stalled"));

	/* A writer that never catches up must not hang exit. */
	rc = run_case(path, "marker-stuck", 6000, &exit_s);
	printf("stuck writer: child exited after %.2fs\n", exit_s);
	check("stuck writer: fatal exit keeps its status", rc == 1);
	check("stuck writer: exit is not held up indefinitely", exit_s < 5.0);

	unlink(path);
	rmdir(dir);
	return failures ? 1 : 0;
}
