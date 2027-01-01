#define WAFFLE_SPIFFS_ALIAS_SHIM_IMPLEMENTATION
#include "spiffs_alias_shim.h"

#include <errno.h>
#include <string.h>

#include <map>
#include <string>

namespace {

struct Object {
    std::string data;
    bool dataDeleted = false;
};

struct Cookie {
    int objectId;
    std::string path;
    size_t position = 0;
    bool readable = false;
    bool writable = false;
    bool append = false;
    bool failed = false;
};

std::map<std::string, int> names;
std::map<int, Object> objects;
int nextObjectId = 1;
std::string failWritePath;
int failWriteCount = 0;
std::string failRemovePath;
int failRemoveCount = 0;

Object *findObject(const char *path, int *objectId = nullptr) {
    auto name = names.find(path);
    if (name == names.end()) return nullptr;
    if (objectId != nullptr) *objectId = name->second;
    auto object = objects.find(name->second);
    return object == objects.end() ? nullptr : &object->second;
}

ssize_t readCookie(void *opaque, char *buffer, size_t size) {
    Cookie *cookie = static_cast<Cookie *>(opaque);
    auto object = objects.find(cookie->objectId);
    if (object == objects.end()) {
        cookie->failed = true;
        errno = ENOENT;
        return -1;
    }
    if (!cookie->readable) {
        cookie->failed = true;
        errno = EBADF;
        return -1;
    }
    const std::string &data = object->second.data;
    // SPIFFS can report EOF for a zero-length object without visiting a data
    // page, even if an alias removal marked the shared object deleted.
    if (data.empty()) return 0;
    if (object->second.dataDeleted) {
        cookie->failed = true;
        errno = ENOENT;
        return -1;
    }
    if (cookie->position >= data.size()) return 0;
    size_t count = data.size() - cookie->position;
    if (count > size) count = size;
    memcpy(buffer, data.data() + cookie->position, count);
    cookie->position += count;
    return static_cast<ssize_t>(count);
}

ssize_t writeCookie(void *opaque, const char *buffer, size_t size) {
    Cookie *cookie = static_cast<Cookie *>(opaque);
    auto object = objects.find(cookie->objectId);
    if (object == objects.end() || object->second.dataDeleted) {
        cookie->failed = true;
        errno = ENOENT;
        return 0;
    }
    if (!cookie->writable) {
        cookie->failed = true;
        errno = EBADF;
        return 0;
    }
    if (!failWritePath.empty() && cookie->path == failWritePath && failWriteCount > 0) {
        failWriteCount--;
        cookie->failed = true;
        errno = EIO;
        return 0;
    }
    if (cookie->append) cookie->position = object->second.data.size();
    std::string &data = object->second.data;
    if (cookie->position > data.size()) data.resize(cookie->position, '\0');
    if (cookie->position + size > data.size()) data.resize(cookie->position + size);
    if (size > 0) memcpy(&data[cookie->position], buffer, size);
    cookie->position += size;
    return static_cast<ssize_t>(size);
}

int seekCookie(void *opaque, off64_t *position, int origin) {
    Cookie *cookie = static_cast<Cookie *>(opaque);
    auto object = objects.find(cookie->objectId);
    if (object == objects.end() || object->second.dataDeleted) {
        cookie->failed = true;
        errno = ENOENT;
        return -1;
    }
    off64_t base = 0;
    if (origin == SEEK_CUR) base = static_cast<off64_t>(cookie->position);
    else if (origin == SEEK_END) base = static_cast<off64_t>(object->second.data.size());
    else if (origin != SEEK_SET) {
        errno = EINVAL;
        return -1;
    }
    const off64_t updated = base + *position;
    if (updated < 0) {
        errno = EINVAL;
        return -1;
    }
    cookie->position = static_cast<size_t>(updated);
    *position = updated;
    return 0;
}

int closeCookie(void *opaque) {
    Cookie *cookie = static_cast<Cookie *>(opaque);
    const bool failed = cookie->failed;
    delete cookie;
    return failed ? -1 : 0;
}

int createObject(const char *path, const char *content) {
    const int objectId = nextObjectId++;
    Object object;
    object.data = content == nullptr ? "" : content;
    objects[objectId] = object;
    names[path] = objectId;
    return objectId;
}

}  // namespace

extern "C" {

FILE *waffleShimFopen(const char *path, const char *mode) {
    if (path == nullptr || mode == nullptr) {
        errno = EINVAL;
        return nullptr;
    }
    const bool writeMode = strchr(mode, 'w') != nullptr;
    const bool appendMode = strchr(mode, 'a') != nullptr;
    const bool plusMode = strchr(mode, '+') != nullptr;
    int objectId = 0;
    Object *object = findObject(path, &objectId);
    if (object == nullptr) {
        if (!writeMode && !appendMode) {
            errno = ENOENT;
            return nullptr;
        }
        objectId = createObject(path, "");
        object = &objects[objectId];
    } else if (writeMode) {
        // This is the truncation side of the copy protocol. Alias-specific
        // read invalidation is injected explicitly by the regression fixture.
        object->data.clear();
        object->dataDeleted = false;
    }

    Cookie *cookie = new Cookie;
    cookie->objectId = objectId;
    cookie->path = path;
    cookie->readable = mode[0] == 'r' || plusMode;
    cookie->writable = writeMode || appendMode || plusMode;
    cookie->append = appendMode;
    cookie->position = appendMode ? object->data.size() : 0;
    cookie_io_functions_t functions = {
        readCookie, writeCookie, seekCookie, closeCookie
    };
    FILE *stream = fopencookie(cookie, mode, functions);
    if (stream == nullptr) {
        delete cookie;
        return nullptr;
    }
    return stream;
}

int waffleShimFclose(FILE *stream) { return fclose(stream); }
size_t waffleShimFread(void *buffer, size_t size, size_t count, FILE *stream) {
    return fread(buffer, size, count, stream);
}
size_t waffleShimFwrite(const void *buffer, size_t size, size_t count, FILE *stream) {
    return fwrite(buffer, size, count, stream);
}
int waffleShimFputs(const char *text, FILE *stream) { return fputs(text, stream); }
int waffleShimFflush(FILE *stream) { return fflush(stream); }
char *waffleShimFgets(char *buffer, int size, FILE *stream) {
    return fgets(buffer, size, stream);
}
int waffleShimFseek(FILE *stream, long offset, int origin) {
    return fseek(stream, offset, origin);
}
int waffleShimFerror(FILE *stream) { return ferror(stream); }
int waffleShimFeof(FILE *stream) { return feof(stream); }

int waffleShimRemove(const char *path) {
    if (!failRemovePath.empty() && path == failRemovePath && failRemoveCount > 0) {
        failRemoveCount--;
        errno = EIO;
        return -1;
    }
    auto name = names.find(path);
    if (name == names.end()) {
        errno = ENOENT;
        return -1;
    }
    const int objectId = name->second;
    names.erase(name);
    Object &object = objects[objectId];
    // SPIFFS object data is shared by every alias. Removing one name can
    // therefore delete the data while another index header remains visible.
    object.dataDeleted = true;
    return 0;
}

int waffleShimStat(const char *path, struct stat *st) {
    int objectId = 0;
    Object *object = findObject(path, &objectId);
    if (object == nullptr || st == nullptr) {
        errno = ENOENT;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0666;
    st->st_size = static_cast<off_t>(object->data.size());
    return 0;
}

void waffleShimReset(void) {
    names.clear();
    objects.clear();
    nextObjectId = 1;
    failWritePath.clear();
    failWriteCount = 0;
    failRemovePath.clear();
    failRemoveCount = 0;
}

void waffleShimCreate(const char *path, const char *content) {
    auto existing = names.find(path);
    if (existing != names.end()) names.erase(existing);
    createObject(path, content);
}

void waffleShimAlias(const char *aliasPath, const char *existingPath) {
    auto existing = names.find(existingPath);
    if (existing == names.end()) return;
    names[aliasPath] = existing->second;
}

void waffleShimSetDataDeleted(const char *path, int deleted) {
    Object *object = findObject(path);
    if (object != nullptr) object->dataDeleted = deleted != 0;
}

int waffleShimExists(const char *path) {
    return names.find(path) == names.end() ? 0 : 1;
}

int waffleShimNameCount(const char *path) {
    auto name = names.find(path);
    if (name == names.end()) return 0;
    int count = 0;
    for (const auto &entry : names) {
        if (entry.second == name->second) count++;
    }
    return count;
}

int waffleShimSameObject(const char *firstPath, const char *secondPath) {
    auto first = names.find(firstPath);
    auto second = names.find(secondPath);
    return first != names.end() && second != names.end() &&
           first->second == second->second;
}

const char *waffleShimData(const char *path) {
    Object *object = findObject(path);
    return object == nullptr ? nullptr : object->data.c_str();
}

void waffleShimFailWrites(const char *path, int count) {
    failWritePath = path == nullptr ? "" : path;
    failWriteCount = count;
}

void waffleShimFailRemoves(const char *path, int count) {
    failRemovePath = path == nullptr ? "" : path;
    failRemoveCount = count;
}

}  // extern "C"
