/*
 * EmotionPSX — ISO 9660 Directory & SYSTEM.CNF Reader
 */
#ifndef EMOTION_ISO_FS_H
#define EMOTION_ISO_FS_H

#include <stddef.h>
#include <stdint.h>

int ISOFS_Init(void);
int ISOFS_FindFile(const char *path, uint32_t *lba_out, uint32_t *size_out);
int ISOFS_ReadBootPath(char *out_path, size_t max_len);
int ISOFS_ReadFile(uint32_t lba, uint32_t size, uint8_t *dst, uint32_t cap);

#endif /* EMOTION_ISO_FS_H */
