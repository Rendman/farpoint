// Initramfs /init for the Farpoint test guest (statically linked).
//
// Mounts the host kernel's module tree (virtiofs tag "hostmods", read-only)
// at /usr/lib/modules/<release> inside the guest's root filesystem, then
// switches root to /dev/vda1 and starts Debian's init. On any failure it
// prints the reason to the serial console and starts a busybox rescue shell.
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

static void fail(const char *what)
{
	fprintf(stderr, "farpoint-initramfs: %s: %s; starting rescue shell\n", what, strerror(errno));
	execl("/bin/busybox", "sh", (char *)NULL);
	for (;;)
		pause();
}

static void mkdirs(const char *path)
{
	char buf[256];
	size_t i, n = strlen(path);

	if (n >= sizeof(buf))
		return;
	memcpy(buf, path, n + 1);
	for (i = 1; i <= n; i++)
		if (buf[i] == '/' || buf[i] == '\0') {
			char c = buf[i];
			buf[i] = '\0';
			mkdir(buf, 0755);
			buf[i] = c;
		}
}

int main(void)
{
	struct utsname u;
	char moddir[256];

	mkdir("/dev", 0755);
	mkdir("/mods", 0755);
	mkdir("/newroot", 0755);
	if (mount("dev", "/dev", "devtmpfs", 0, NULL) && errno != EBUSY)
		fail("mount devtmpfs");
	if (mount("hostmods", "/mods", "virtiofs", MS_RDONLY, NULL))
		fail("mount virtiofs hostmods");
	if (mount("/dev/vda1", "/newroot", "ext4", 0, NULL))
		fail("mount /dev/vda1");
	uname(&u);
	snprintf(moddir, sizeof(moddir), "/newroot/usr/lib/modules/%s", u.release);
	mkdirs(moddir);
	if (mount("/mods", moddir, NULL, MS_MOVE, NULL))
		fail("move module tree");
	if (mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL))
		fail("move /dev");
	if (chdir("/newroot"))
		fail("chdir /newroot");
	if (mount(".", "/", NULL, MS_MOVE, NULL))
		fail("move root");
	if (chroot("."))
		fail("chroot");
	if (chdir("/"))
		fail("chdir /");
	fprintf(stderr, "farpoint-initramfs: host modules at %s; starting /sbin/init\n", moddir + 8);
	execl("/sbin/init", "/sbin/init", (char *)NULL);
	fail("exec /sbin/init");
	return 1;
}
