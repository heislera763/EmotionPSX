#ifndef DISC_PICKER_H
#define DISC_PICKER_H

enum {
    DISC_PATH_SIZE = 512,
    PICK_OK        = 0,
    PICK_EXIT_OPL  = 1,
    PICK_ERROR     = -1,
};

int pick_discs(const char *root, const char *preferred_subdir,
               char first[DISC_PATH_SIZE], char swap[DISC_PATH_SIZE]);

#endif
