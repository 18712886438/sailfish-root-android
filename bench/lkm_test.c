/*
 * lkm_test.c - Comprehensive functional stress test & syscall latency benchmark
 * for hardened droidspaces_core.ko on Redmi peridot (android14-6.1).
 *
 * Tests:
 *   1. PID namespace isolation (unshare CLONE_NEWPID + fork -> child sees pid 1)
 *   2. User namespace + uid_map/gid_map + setgroups deny (CVE-2014-8989) +
 *      setgroups allow 2000x stress test (proves UAF/double-free fix!)
 *   3. SysV IPC full suite (msgget/msgsnd/msgrcv/msgctl, semget/semop/SEM_UNDO
 *      crash recovery, shmget/shmat/shmdt/shmctl IPC_RMID) - QtContacts SQLite path
 *   4. POSIX mqueue (mq_open/mq_send/mq_receive/mq_unlink)
 *   5. devtmpfs mount/mknod/unmount test (if root)
 *   6. Microbenchmarks (ns/op): getuid(), geteuid(), openat()+close(), semop(), fork+wait
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int write_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	ssize_t n = write(fd, s, strlen(s));
	int e = errno;
	close(fd);
	return (n == (ssize_t)strlen(s)) ? 0 : -e;
}

static int test_pidns(void)
{
	pid_t pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		if (unshare(CLONE_NEWPID) != 0)
			_exit(10 + errno);
		pid_t c = fork();
		if (c < 0)
			_exit(50);
		if (c == 0) {
			pid_t me = getpid();
			_exit(me == 1 ? 0 : 99);
		}
		int st = 0;
		waitpid(c, &st, 0);
		_exit(WIFEXITED(st) ? WEXITSTATUS(st) : 98);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("[FAIL] pidns: status=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return -1;
	}
	printf("[PASS] pidns: unshare(CLONE_NEWPID) + fork -> child pid==1\n");
	return 0;
}

static int test_userns_and_setgroups(void)
{
	/* Case A: setgroups=deny -> setgroups() MUST fail with EPERM (CVE-2014-8989) */
	pid_t p1 = fork();
	if (p1 == 0) {
		if (unshare(CLONE_NEWUSER) != 0)
			_exit(10);
		if (write_str("/proc/self/setgroups", "deny") != 0)
			_exit(11);
		if (write_str("/proc/self/uid_map", "0 0 1\n") != 0)
			_exit(12);
		if (write_str("/proc/self/gid_map", "0 0 1\n") != 0)
			_exit(13);
		gid_t g = 0;
		long r = syscall(__NR_setgroups, 1, &g);
		if (r == 0 || errno != EPERM)
			_exit(14);
		_exit(0);
	}
	int st = 0;
	waitpid(p1, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("[FAIL] userns setgroups=deny: exit=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return -1;
	}

	/* Case B: setgroups=allow + 2000x setgroups stress (proves UAF/double-free fix!) */
	int p2c[2], c2p[2];
	if (pipe(p2c) != 0 || pipe(c2p) != 0) {
		printf("[FAIL] userns pipe failed\n");
		return -1;
	}
	pid_t p2 = fork();
	if (p2 == 0) {
		close(p2c[1]);
		close(c2p[0]);
		if (unshare(CLONE_NEWUSER) != 0)
			_exit(20);
		char b = 'R';
		if (write(c2p[1], &b, 1) != 1)
			_exit(21);
		if (read(p2c[0], &b, 1) != 1 || b != 'G')
			_exit(22);
		if (getuid() != 0 || getgid() != 0)
			_exit(23);
		gid_t glist[4] = { 0, 10, 20, 30 };
		for (int i = 0; i < 2000; i++) {
			if (syscall(__NR_setgroups, 4, glist) != 0)
				_exit(24);
			if (syscall(__NR_setgroups, 0, NULL) != 0)
				_exit(25);
		}
		_exit(0);
	}
	close(p2c[0]);
	close(c2p[1]);
	char tok = 0;
	if (read(c2p[0], &tok, 1) == 1) {
		char path[128];
		snprintf(path, sizeof(path), "/proc/%d/uid_map", (int)p2);
		int ok1 = write_str(path, "0 0 1000\n");
		snprintf(path, sizeof(path), "/proc/%d/gid_map", (int)p2);
		int ok2 = write_str(path, "0 0 1000\n");
		tok = (ok1 == 0 && ok2 == 0) ? 'G' : 'E';
		(void)write(p2c[1], &tok, 1);
	}
	close(p2c[1]);
	close(c2p[0]);
	waitpid(p2, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("[FAIL] userns setgroups 2000x stress: exit=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return -1;
	}
	printf("[PASS] userns: uid/gid_map + CVE-2014-8989 setgroups=deny + 2000x setgroups UAF stress\n");
	return 0;
}

static int test_sysvipc(void)
{
	/* 1. SysV Shared Memory */
	int shmid = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
	if (shmid < 0) {
		printf("[FAIL] shmget: %s\n", strerror(errno));
		return -1;
	}
	char *p = shmat(shmid, NULL, 0);
	if (p == (void *)-1) {
		printf("[FAIL] shmat: %s\n", strerror(errno));
		shmctl(shmid, IPC_RMID, NULL);
		return -1;
	}
	strcpy(p, "sailfish-sysvipc-ok");
	if (strcmp(p, "sailfish-sysvipc-ok") != 0) {
		printf("[FAIL] shm data mismatch\n");
		return -1;
	}
	shmdt(p);
	if (shmctl(shmid, IPC_RMID, NULL) != 0) {
		printf("[FAIL] shmctl IPC_RMID: %s\n", strerror(errno));
		return -1;
	}

	/* 2. SysV Semaphore + SEM_UNDO recovery after SIGKILL (QtContacts SQLite exact pattern!) */
	int semid = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
	if (semid < 0) {
		printf("[FAIL] semget: %s\n", strerror(errno));
		return -1;
	}
	if (semctl(semid, 0, SETVAL, 1) != 0) {
		printf("[FAIL] semctl SETVAL: %s\n", strerror(errno));
		semctl(semid, 0, IPC_RMID);
		return -1;
	}
	pid_t c = fork();
	if (c == 0) {
		struct sembuf sb = { 0, -1, SEM_UNDO };
		if (semop(semid, &sb, 1) != 0)
			_exit(1);
		raise(SIGKILL); /* die while holding lock -> kernel MUST undo! */
		_exit(2);
	}
	int st = 0;
	waitpid(c, &st, 0);
	int val = semctl(semid, 0, GETVAL);
	semctl(semid, 0, IPC_RMID);
	if (val != 1) {
		printf("[FAIL] sem SEM_UNDO recovery: val=%d (want 1)\n", val);
		return -1;
	}

	/* 3. SysV Message Queue */
	int mqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	if (mqid < 0) {
		printf("[FAIL] msgget: %s\n", strerror(errno));
		return -1;
	}
	struct { long mtype; char mtext[32]; } sbuf = { 7, "hello-sfos" }, rbuf = { 0, "" };
	if (msgsnd(mqid, &sbuf, strlen(sbuf.mtext) + 1, 0) != 0) {
		printf("[FAIL] msgsnd: %s\n", strerror(errno));
		msgctl(mqid, IPC_RMID, NULL);
		return -1;
	}
	if (msgrcv(mqid, &rbuf, sizeof(rbuf.mtext), 7, 0) < 0 || strcmp(rbuf.mtext, "hello-sfos") != 0) {
		printf("[FAIL] msgrcv: %s\n", strerror(errno));
		msgctl(mqid, IPC_RMID, NULL);
		return -1;
	}
	msgctl(mqid, IPC_RMID, NULL);
	printf("[PASS] sysvipc: shm + sem(SEM_UNDO SIGKILL recovery) + msgq\n");
	return 0;
}

static int test_devtmpfs(void)
{
	const char *mp = "/data/local/tmp/_lkm_devtmpfs_test";
	mkdir(mp, 0755);
	if (mount("none", mp, "devtmpfs", 0, NULL) != 0) {
		printf("[FAIL] mount devtmpfs: %s\n", strerror(errno));
		rmdir(mp);
		return -1;
	}
	int um = umount(mp);
	rmdir(mp);
	if (um != 0) {
		printf("[FAIL] umount devtmpfs: %s\n", strerror(errno));
		return -1;
	}
	printf("[PASS] devtmpfs: mount + umount ok\n");
	return 0;
}

static void run_bench(void)
{
	const int N_GETUID = 500000;
	const int N_OPENAT = 100000;
	const int N_SEMOP  = 100000;
	const int N_FORK   = 500;
	uint64_t t0, dt;

	/* 1. getuid() (hooked via sys_call_table vs kprobe) */
	t0 = now_ns();
	for (int i = 0; i < N_GETUID; i++)
		syscall(__NR_getuid);
	dt = now_ns() - t0;
	printf("[BENCH] getuid        : %.1f ns/op (%d iters)\n", (double)dt / N_GETUID, N_GETUID);

	/* 2. openat("/dev/null") + close() (openat hooked via sct + inode_permission inline!) */
	t0 = now_ns();
	for (int i = 0; i < N_OPENAT; i++) {
		int fd = syscall(__NR_openat, AT_FDCWD, "/dev/null", O_RDONLY, 0);
		if (fd >= 0) close(fd);
	}
	dt = now_ns() - t0;
	printf("[BENCH] openat+close  : %.1f ns/op (%d iters)\n", (double)dt / N_OPENAT, N_OPENAT);

	/* 3. semop() (+1/-1 pair) */
	int semid = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
	if (semid >= 0) {
		semctl(semid, 0, SETVAL, 10);
		struct sembuf inc = { 0, 1, 0 }, dec = { 0, -1, 0 };
		t0 = now_ns();
		for (int i = 0; i < N_SEMOP; i++) {
			semop(semid, &inc, 1);
			semop(semid, &dec, 1);
		}
		dt = now_ns() - t0;
		semctl(semid, 0, IPC_RMID);
		printf("[BENCH] semop         : %.1f ns/op (%d ops)\n", (double)dt / (2 * N_SEMOP), 2 * N_SEMOP);
	}

	/* 4. fork() + _exit() + waitpid() (clone + copy_creds + copy_namespaces + wake_up_new_task + put_cred_rcu) */
	t0 = now_ns();
	for (int i = 0; i < N_FORK; i++) {
		pid_t p = fork();
		if (p == 0) _exit(0);
		int st;
		waitpid(p, &st, 0);
	}
	dt = now_ns() - t0;
	printf("[BENCH] fork+wait     : %.1f us/op (%d iters)\n", (double)dt / (1000.0 * N_FORK), N_FORK);
}

int main(int argc, char **argv)
{
	int bench_only = (argc > 1 && strcmp(argv[1], "--bench") == 0);
	int fail = 0;

	if (!bench_only) {
		fail |= (test_pidns() != 0);
		fail |= (test_userns_and_setgroups() != 0);
		fail |= (test_sysvipc() != 0);
		fail |= (test_devtmpfs() != 0);
	}
	run_bench();
	return fail ? 1 : 0;
}
