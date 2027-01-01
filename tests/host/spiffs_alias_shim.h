#ifndef WAFFLE_SPIFFS_ALIAS_SHIM_H
#define WAFFLE_SPIFFS_ALIAS_SHIM_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdio.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

FILE *waffleShimFopen(const char *path, const char *mode);
int waffleShimFclose(FILE *stream);
size_t waffleShimFread(void *buffer, size_t size, size_t count, FILE *stream);
size_t waffleShimFwrite(const void *buffer, size_t size, size_t count, FILE *stream);
int waffleShimFputs(const char *text, FILE *stream);
int waffleShimFflush(FILE *stream);
char *waffleShimFgets(char *buffer, int size, FILE *stream);
int waffleShimFseek(FILE *stream, long offset, int origin);
int waffleShimFerror(FILE *stream);
int waffleShimFeof(FILE *stream);
int waffleShimRemove(const char *path);
int waffleShimStat(const char *path, struct stat *st);

void waffleShimReset(void);
void waffleShimCreate(const char *path, const char *content);
void waffleShimAlias(const char *aliasPath, const char *existingPath);
void waffleShimSetDataDeleted(const char *path, int deleted);
int waffleShimExists(const char *path);
int waffleShimNameCount(const char *path);
int waffleShimSameObject(const char *firstPath, const char *secondPath);
const char *waffleShimData(const char *path);
void waffleShimFailWrites(const char *path, int count);
void waffleShimFailRemoves(const char *path, int count);

#ifdef __cplusplus
}
#endif

#ifndef WAFFLE_SPIFFS_ALIAS_SHIM_IMPLEMENTATION
#define fopen(path, mode) waffleShimFopen((path), (mode))
#define fclose(stream) waffleShimFclose((stream))
#define fread(buffer, size, count, stream) \
    waffleShimFread((buffer), (size), (count), (stream))
#define fwrite(buffer, size, count, stream) \
    waffleShimFwrite((buffer), (size), (count), (stream))
#define fputs(text, stream) waffleShimFputs((text), (stream))
#define fflush(stream) waffleShimFflush((stream))
#define fgets(buffer, size, stream) waffleShimFgets((buffer), (size), (stream))
#define fseek(stream, offset, origin) waffleShimFseek((stream), (offset), (origin))
#define ferror(stream) waffleShimFerror((stream))
#define feof(stream) waffleShimFeof((stream))
#define remove(path) waffleShimRemove((path))
#define stat(path, st) waffleShimStat((path), (st))
#endif

#endif
