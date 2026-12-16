/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * madvise_dontneed_cut_test: stress test for cutting an area while
 * madvise(MADV_DONTNEED) reads a file page into it.
 *
 * MADV_DONTNEED on a private file mapping replaces a private page with the
 * file's content. When that content isn't in memory, it inserts a busy page
 * into the area's cache, unlocks everything, reads the file into the page,
 * relocks the cache and marks the page unbusy. If munmap() cuts the area in
 * the middle meanwhile, VMCache::Adopt() takes that busy page out of the cache
 * instead of moving it to the new cache with the others. The read path then
 * marked a page unbusy in a cache it no longer belonged to, and the kernel
 * panicked with "ASSERT FAILED (VMCache.h): page->Cache() == this" (or,
 * without KDEBUG, with "cache ... to be deleted still has removed busy pages"
 * when the area went away). Freeing the page instead isn't enough either: the
 * offset, now in the new cache, still shows the private page through the
 * source cache, so madvise() must advise it again there.
 *
 * Each round maps a file MAP_PRIVATE, writes to every page, so that each gets
 * a private copy, and fork()s: the child keeps those copies alive in what is
 * now a source cache of the parent's area, which is what makes MADV_DONTNEED
 * replace them. Opening the file with O_NOCACHE then drops its pages from the
 * file cache (on BFS), so that MADV_DONTNEED has to read every page from disk.
 * A thread calls madvise(MADV_DONTNEED) on the odd pages one by one, in
 * ascending order, while the main thread munmap()s the even page just below
 * each, which cuts the area in the middle and moves the page being read to a
 * new cache. At the end of the round every odd page must hold the file's
 * content, and every even page that wasn't cut its private content.
 *
 * Before the rounds, the test times MADV_DONTNEED per page with the file's
 * pages in memory (copied) and after dropping them (read from disk), and
 * prints both: the second must be clearly slower, or the read path isn't hit.
 *
 * usage: madvise_dontneed_cut_test [seconds [file-MB [file]]]
 *   seconds defaults to 300, file-MB to 8; file defaults to
 *   /boot/system/cache/tmp/madvise_dontneed_cut_test.data and must be on BFS
 *   (O_NOCACHE drops a file's pages there). It is created and removed again.
 *
 * Exit codes: 0 passed, 1 wrong data or a failing madvise(), 2 the setup
 * couldn't be made (file, mapping, fork(), O_NOCACHE).
 */

#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>


#define WORD_STEP	61
	// only every 61st word of a page is written and checked


static const char* sPath;
static size_t sPages;
static uint8_t* sMap;
static uint8_t* sCut;
static uint32_t sRound;
	// counts every set-up, for the private pattern
static int sRounds;
	// rounds with cuts done, for the reports (0 while timing)
static int sChildPipe = -1;
static pid_t sChild = -1;

static volatile int32 sTarget;
	// odd page the madvise() thread is about to advise
static volatile int32 sCutDone;
	// odd page below which the main thread has cut
static int64_t sAdviseErrors;
static bigtime_t sAdviseTime;


static void
report(const char* format, ...)
{
	char line[512];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);

	fputs(line, stdout);
	fflush(stdout);

	int fd = open("/dev/dprintf", O_WRONLY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}


static uint32_t
file_pattern(size_t page, size_t word)
{
	return (uint32_t)(page * 2654435761u) ^ (uint32_t)word ^ 0x5a5a0000u;
}


static uint32_t
private_pattern(size_t page, size_t word)
{
	// never equal to the file's pattern
	return file_pattern(page, word) ^ (0x80000000u | (sRound << 8));
}


static int
page_matches(size_t page, uint32_t (*pattern)(size_t, size_t))
{
	const uint32_t* words = (const uint32_t*)(sMap + page * B_PAGE_SIZE);
	for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32_t); i += WORD_STEP) {
		if (words[i] != pattern(page, i))
			return 0;
	}
	return 1;
}


static int
create_file(void)
{
	int fd = open(sPath, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		report("madvise_dontneed_cut_test: %s: %s\n", sPath, strerror(errno));
		return 0;
	}
	uint32_t words[B_PAGE_SIZE / sizeof(uint32_t)];
	for (size_t page = 0; page < sPages; page++) {
		for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32_t); i++)
			words[i] = file_pattern(page, i);
		if (write(fd, words, B_PAGE_SIZE) != B_PAGE_SIZE) {
			report("madvise_dontneed_cut_test: write: %s\n", strerror(errno));
			close(fd);
			return 0;
		}
	}
	fsync(fd);
	close(fd);
	return 1;
}


/*!	Maps the file privately, gives every page a private copy, and fork()s a
	child that keeps those copies in a source cache of the mapping's cache.
	With \a dropFilePages, the file's pages are dropped from the file cache.
*/
static int
set_up(int dropFilePages)
{
	sRound++;

	int fd = open(sPath, O_RDWR);
	if (fd < 0) {
		report("madvise_dontneed_cut_test: %s: %s\n", sPath, strerror(errno));
		return 0;
	}
	void* address = mmap(NULL, sPages * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE, fd, 0);
	close(fd);
	if (address == MAP_FAILED) {
		report("madvise_dontneed_cut_test: mmap: %s\n", strerror(errno));
		return 0;
	}
	sMap = (uint8_t*)address;
	memset(sCut, 0, sPages);

	// Write before reading anything, so that no page of the file is mapped:
	// O_NOCACHE couldn't drop it.
	for (size_t page = 0; page < sPages; page++) {
		uint32_t* words = (uint32_t*)(sMap + page * B_PAGE_SIZE);
		for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32_t); i += WORD_STEP)
			words[i] = private_pattern(page, i);
	}

	int fds[2];
	if (pipe(fds) != 0) {
		report("madvise_dontneed_cut_test: pipe: %s\n", strerror(errno));
		return 0;
	}
	sChild = fork();
	if (sChild < 0) {
		report("madvise_dontneed_cut_test: fork: %s\n", strerror(errno));
		return 0;
	}
	if (sChild == 0) {
		// Keep the private pages in the source cache until the parent is
		// done: when the child goes, the caches are merged again.
		char c;
		close(fds[1]);
		read(fds[0], &c, 1);
		_exit(0);
	}
	close(fds[0]);
	sChildPipe = fds[1];

	if (dropFilePages) {
		// BFS removes all of a file's pages from its cache when it is opened
		// with O_NOCACHE (file_cache_disable()).
		fd = open(sPath, O_RDONLY | O_NOCACHE);
		if (fd < 0) {
			report("madvise_dontneed_cut_test: open with O_NOCACHE: %s\n",
				strerror(errno));
			return 0;
		}
		close(fd);
	}
	return 1;
}


static void
tear_down(void)
{
	munmap(sMap, sPages * B_PAGE_SIZE);
	sMap = NULL;
	if (sChildPipe >= 0)
		close(sChildPipe);
	sChildPipe = -1;
	if (sChild > 0)
		waitpid(sChild, NULL, 0);
	sChild = -1;
}


/*!	Returns the number of pages with wrong data; reports the first ones. */
static size_t
check(void)
{
	size_t bad = 0;
	for (size_t page = 0; page < sPages; page++) {
		if (sCut[page])
			continue;
		// odd pages were advised, even ones not
		int advised = (page & 1) != 0;
		if (page_matches(page, advised ? file_pattern : private_pattern))
			continue;
		if (bad++ < 5) {
			report("madvise_dontneed_cut_test: round %d: page %zu has %s, "
				"not %s\n", sRounds + 1, page,
				page_matches(page, advised ? private_pattern : file_pattern)
					? (advised ? "its private content" : "the file's content")
					: "other data",
				advised ? "the file's content" : "its private content");
		}
	}
	return bad;
}


/*!	Advises the odd pages one by one, each after the main thread has cut the
	page below the previous one.
*/
static void*
adviser(void* _unused)
{
	bigtime_t start = system_time();
	for (size_t page = 1; page < sPages; page += 2) {
		while (atomic_get((int32*)&sCutDone) < (int32)page - 2)
			;
		atomic_set((int32*)&sTarget, (int32)page);
		if (madvise(sMap + page * B_PAGE_SIZE, B_PAGE_SIZE, MADV_DONTNEED)
				!= 0) {
			if (sAdviseErrors++ < 5) {
				report("madvise_dontneed_cut_test: round %d: madvise() of "
					"page %zu: %s\n", sRounds + 1, page, strerror(errno));
			}
		}
	}
	sAdviseTime = system_time() - start;
	return NULL;
}


/*!	Times MADV_DONTNEED of the odd pages without any cuts, in microseconds
	per page, or returns -1.
*/
static bigtime_t
time_advice(int dropFilePages)
{
	if (!set_up(dropFilePages))
		return -1;
	bigtime_t start = system_time();
	for (size_t page = 1; page < sPages; page += 2) {
		if (madvise(sMap + page * B_PAGE_SIZE, B_PAGE_SIZE, MADV_DONTNEED)
				!= 0) {
			report("madvise_dontneed_cut_test: madvise(): %s\n",
				strerror(errno));
			sAdviseErrors++;
			break;
		}
	}
	bigtime_t perPage = (system_time() - start) / (bigtime_t)(sPages / 2);
	size_t bad = check();
	tear_down();
	return bad != 0 || sAdviseErrors != 0 ? -2 : perPage;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 300;
	sPages = ((size_t)(argc > 2 ? atoi(argv[2]) : 8) << 20) / B_PAGE_SIZE;
	sPath = argc > 3 ? argv[3]
		: "/boot/system/cache/tmp/madvise_dontneed_cut_test.data";
	if (sPages < 4)
		sPages = 4;
	sCut = (uint8_t*)calloc(sPages, 1);

	report("madvise_dontneed_cut_test: start, %d s, file %zu pages (%s)\n",
		seconds, sPages, sPath);

	if (sCut == NULL || !create_file())
		return 2;

	// Show that the file is read: its pages are copied when they're in
	// memory, which takes a fraction of the time.
	bigtime_t copied = time_advice(0);
	bigtime_t read = copied >= 0 ? time_advice(1) : copied;
	if (copied == -2 || read == -2) {
		report("madvise_dontneed_cut_test: FAILED without any cuts\n");
		unlink(sPath);
		return 1;
	}
	if (copied < 0 || read < 0) {
		unlink(sPath);
		return 2;
	}
	report("madvise_dontneed_cut_test: MADV_DONTNEED takes %lld us per page "
		"with the file's pages in memory, %lld us without (%s)\n",
		(long long)copied, (long long)read,
		read >= 3 * copied + 5 ? "read from the file"
			: "NOT clearly slower: the file may not be read");

	// Let the main thread cut while the page is read at most this long
	// after the madvise() call started; it's mostly read when the
	// cut gets the address space lock.
	bigtime_t maxDelay = read + read / 2;

	bigtime_t end = system_time() + (bigtime_t)seconds * 1000000;
	int64_t cuts = 0, cutErrors = 0, advised = 0, badPages = 0;
	while (system_time() < end && badPages == 0 && sAdviseErrors == 0) {
		if (!set_up(1)) {
			unlink(sPath);
			return 2;
		}

		sTarget = -1;
		sCutDone = -1;
		pthread_t thread;
		pthread_create(&thread, NULL, adviser, NULL);

		for (size_t page = 1; page < sPages; page += 2) {
			while (atomic_get((int32*)&sTarget) < (int32)page)
				;
			if (page > 1) {
				// Cut the page below while the page is being advised, so
				// that the piece of the area above moves to a new cache.
				bigtime_t until = system_time() + rand() % (maxDelay + 1);
				while (system_time() < until)
					;
				if (munmap(sMap + (page - 1) * B_PAGE_SIZE, B_PAGE_SIZE)
						== 0) {
					sCut[page - 1] = 1;
					cuts++;
				} else
					cutErrors++;
			}
			atomic_set((int32*)&sCutDone, (int32)page);
		}
		pthread_join(thread, NULL);

		badPages += check();
		advised += sPages / 2;
		tear_down();
		sRounds++;
		if (sRounds % 10 == 0 || badPages != 0) {
			report("madvise_dontneed_cut_test: round %d: %lld cuts, "
				"MADV_DONTNEED took %lld us per page\n", sRounds,
				(long long)cuts,
				(long long)(sAdviseTime / (bigtime_t)(sPages / 2)));
		}
	}
	unlink(sPath);

	if (badPages != 0 || sAdviseErrors != 0) {
		report("madvise_dontneed_cut_test: FAILED in round %d: %lld pages "
			"with wrong data, %lld madvise() errors\n", sRounds,
			(long long)badPages, (long long)sAdviseErrors);
		return 1;
	}

	report("madvise_dontneed_cut_test: done after %d rounds without a panic: "
		"%lld cuts (%lld failed), %lld pages advised and checked\n", sRounds,
		(long long)cuts, (long long)cutErrors, (long long)advised);
	return 0;
}
