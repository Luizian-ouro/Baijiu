/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Commands of lsw-net that are in files of their own. */

/* names of the interfaces that frames are diverted to, before the index of the interface and the level */
#define DIVERT_IN	"lswi"
#define DIVERT_OUT	"lswo"

int usage(void);
int send_files(const int *fds, unsigned int count);

int capture(int argc, char **argv);
int divert(int argc, char **argv);
