#ifndef DYNFILEFS_UPGRADE_H
#define DYNFILEFS_UPGRADE_H
int upgrade400(const char *source, const char *destination);
int upgrade_command(int argc, char **argv);
#endif
