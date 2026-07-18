#include <stdio.h>
#include <string.h>

#define main dynblk_entrypoint
#include "../dynblk.c"
#undef main

static int test_mount_options(void)
{
    size_MB = 0;
    split_size_MB = 0;
    option_parse_error = 0;
    free(fuse_options);
    fuse_options = NULL;

    set_options("rw,size=64,split=16,default_permissions");

    if (size_MB != 64 || split_size_MB != 16 || option_parse_error ||
        fuse_options == NULL || strcmp(fuse_options, "rw,default_permissions") != 0) {
        fprintf(stderr, "-o parser produced size=%lld split=%lld\n",
                (long long)size_MB, (long long)split_size_MB);
        free(fuse_options);
        fuse_options = NULL;
        return 1;
    }
    set_options("ro");
    if (strcmp(fuse_options, "rw,default_permissions,ro") != 0) {
        fprintf(stderr, "repeated FUSE options were not preserved\n");
        free(fuse_options);
        fuse_options = NULL;
        return 1;
    }
    free(fuse_options);
    fuse_options = NULL;
    return 0;
}

static int test_size_parsing(void)
{
    off_t bytes;

    option_parse_error = 0;
    set_size_MB("-12");
    if (size_MB != 12 || option_parse_error) {
        fprintf(stderr, "legacy negative size coercion changed\n");
        return 1;
    }
    set_size_MB("12junk");
    if (!option_parse_error) {
        fprintf(stderr, "malformed size was accepted\n");
        return 1;
    }
    option_parse_error = 0;
    set_split_size_MB("999999999999999999999999999999");
    if (!option_parse_error) {
        fprintf(stderr, "overflowing split size was accepted\n");
        return 1;
    }
    if (mb_to_bytes(64, &bytes) != 0 || bytes != 64 * 1024 * 1024) {
        fprintf(stderr, "megabyte conversion failed\n");
        return 1;
    }
    return 0;
}

static int test_read_at_eof(void)
{
    char bytes[2] = {1, 1};
    size_t index_size;

    virtual_size = DATA_BLOCK_SIZE;
    split_size = DATA_BLOCK_SIZE;
    max_files = 1;
    offset_block_size = sizeof(off_t);

    if (dynblk_read(dynblk_path, bytes, 1, virtual_size, NULL) != 0) {
        fprintf(stderr, "read at EOF did not return zero\n");
        return 1;
    }

    index_size = header_size + sizeof(off_t);
    indexes[0] = calloc(1, index_size);
    if (indexes[0] == NULL)
        return 1;
    if (dynblk_read(dynblk_path, bytes, sizeof(bytes), virtual_size - 1, NULL) != 1 ||
        bytes[0] != 0) {
        fprintf(stderr, "read crossing EOF was not clamped\n");
        free(indexes[0]);
        indexes[0] = NULL;
        return 1;
    }
    free(indexes[0]);
    indexes[0] = NULL;
    return 0;
}

static int test_failed_write_is_not_published(void)
{
    char byte = 1;
    size_t index_size = header_size + sizeof(off_t);
    int result;

    virtual_size = DATA_BLOCK_SIZE;
    split_size = DATA_BLOCK_SIZE;
    max_files = 1;
    offset_block_size = sizeof(off_t);
    indexes[0] = calloc(1, index_size);
    files[0] = fopen("/dev/null", "r");
    last_block_offsets[0] = index_size;
    if (indexes[0] == NULL || files[0] == NULL)
        return 1;

    result = dynblk_write(dynblk_path, &byte, 1, 0, NULL);
    fclose(files[0]);
    files[0] = NULL;
    off_t mapping = -1;
    if (result >= 0 || get_data_offset(0, &mapping) != 0 || mapping != 0) {
        fprintf(stderr, "failed first write published an index mapping\n");
        free(indexes[0]);
        indexes[0] = NULL;
        return 1;
    }
    free(indexes[0]);
    indexes[0] = NULL;
    return 0;
}

static int test_metadata_io(void)
{
    struct metaStruct expected = {400, 16 * 1024 * 1024, 64 * 1024 * 1024};
    struct metaStruct actual = {};
    FILE *file = tmpfile();

    if (file == NULL)
        return 1;
    if (fseeko(file, meta_header_offset, SEEK_SET) != 0 ||
        fwrite(&expected.version, sizeof(expected.version), 1, file) != 1 ||
        fflush(file) != 0 || read_metadata(file, &actual) == 0) {
        fprintf(stderr, "partial metadata was accepted\n");
        fclose(file);
        return 1;
    }
    if (write_metadata(file, &expected) != 0 || fflush(file) != 0 ||
        read_metadata(file, &actual) != 0 ||
        memcmp(&expected, &actual, sizeof(expected)) != 0) {
        fprintf(stderr, "complete metadata did not round-trip\n");
        fclose(file);
        return 1;
    }
    fclose(file);
    return 0;
}

static int test_index_mapping(void)
{
    char *index = NULL;
    size_t map_size = DATA_BLOCK_SIZE + sizeof(off_t);
    FILE *file = tmpfile();

    if (file == NULL)
        return 1;
    if (ftruncate(fileno(file), map_size - 1) != 0 ||
        map_index(file, map_size, &index) == 0) {
        fprintf(stderr, "short index file was mapped\n");
        fclose(file);
        return 1;
    }
    if (ftruncate(fileno(file), map_size) != 0 ||
        map_index(file, map_size, &index) != 0) {
        fprintf(stderr, "complete index file was not mapped\n");
        fclose(file);
        return 1;
    }
    munmap(index, map_size);
    fclose(file);
    return 0;
}

static int test_index_validation(void)
{
    off_t target;
    size_t index_size;

    virtual_size = DATA_BLOCK_SIZE;
    split_size = DATA_BLOCK_SIZE;
    max_files = 1;
    offset_block_size = sizeof(off_t);
    index_size = header_size + offset_block_size;
    indexes[0] = calloc(1, index_size);
    last_block_offsets[0] = index_size + DATA_BLOCK_SIZE;
    if (indexes[0] == NULL)
        return 1;

    target = meta_header_offset;
    memcpy(indexes[0] + header_size, &target, sizeof(target));
    if (get_data_offset(0, &target) != -EIO) {
        fprintf(stderr, "metadata-pointing index was accepted\n");
        free(indexes[0]);
        indexes[0] = NULL;
        return 1;
    }
    target = index_size + DATA_BLOCK_SIZE;
    memcpy(indexes[0] + header_size, &target, sizeof(target));
    if (get_data_offset(0, &target) != 0) {
        fprintf(stderr, "valid format-400 index was rejected\n");
        free(indexes[0]);
        indexes[0] = NULL;
        return 1;
    }
    free(indexes[0]);
    indexes[0] = NULL;
    return 0;
}

static int test_duplicate_index_validation(void)
{
    off_t target;
    size_t index_size;

    virtual_size = 2 * DATA_BLOCK_SIZE;
    split_size = virtual_size;
    max_files = 1;
    offset_block_size = 2 * sizeof(off_t);
    index_size = header_size + offset_block_size;
    indexes[0] = calloc(1, index_size);
    target = index_size + DATA_BLOCK_SIZE;
    last_block_offsets[0] = target;
    if (indexes[0] == NULL)
        return 1;
    memcpy(indexes[0] + header_size, &target, sizeof(target));
    memcpy(indexes[0] + header_size + sizeof(target), &target, sizeof(target));
    if (validate_index(0) == 0) {
        fprintf(stderr, "duplicate physical block mappings were accepted\n");
        free(indexes[0]);
        indexes[0] = NULL;
        return 1;
    }
    free(indexes[0]);
    indexes[0] = NULL;
    return 0;
}

static int test_allocator_recovery(void)
{
    off_t data_start = 6144;

    if (recover_last_block_offset(data_start, data_start) != data_start ||
        recover_last_block_offset(data_start + DATA_BLOCK_SIZE + 1, data_start) !=
            data_start + DATA_BLOCK_SIZE ||
        recover_last_block_offset(data_start + 2 * DATA_BLOCK_SIZE, data_start) !=
            data_start + DATA_BLOCK_SIZE) {
        fprintf(stderr, "allocator tail recovery is incorrect\n");
        return 1;
    }
    return 0;
}

static int test_fsync_barrier(void)
{
    size_t map_size = DATA_BLOCK_SIZE + sizeof(off_t);

    max_files = 1;
    offset_block_size = sizeof(off_t);
    files[0] = tmpfile();
    mainfile = tmpfile();
    if (files[0] == NULL || mainfile == NULL ||
        ftruncate(fileno(files[0]), map_size) != 0 ||
        map_index(files[0], map_size, &indexes[0]) != 0)
        return 1;
    indexes[0][0] = 1;
    if (dynblk_fsync(dynblk_path, 1, NULL) != 0) {
        fprintf(stderr, "fsync barrier failed\n");
        munmap(indexes[0], map_size);
        fclose(files[0]);
        indexes[0] = NULL;
        files[0] = NULL;
        return 1;
    }
    munmap(indexes[0], map_size);
    fclose(files[0]);
    fclose(mainfile);
    indexes[0] = NULL;
    files[0] = NULL;
    mainfile = NULL;
    return 0;
}

static int test_truncate_semantics(void)
{
    virtual_size = 64 * 1024 * 1024;
    max_files = 0;

    if (dynblk_truncate(dynblk_path, virtual_size) != 0 ||
        dynblk_truncate(dynblk_path, 0) != -EOPNOTSUPP ||
        dynblk_truncate(dynblk_path, virtual_size * 2) != -EOPNOTSUPP) {
        fprintf(stderr, "truncate reported a size change it did not perform\n");
        return 1;
    }
    return 0;
}

struct directory_test {
    int capacity;
    int count;
    off_t last_offset;
    char names[3][16];
};

static int directory_filler(void *buffer, const char *name,
                            const struct stat *st, off_t offset)
{
    struct directory_test *test = buffer;
    (void)st;

    if (test->count >= test->capacity) return 1;
    snprintf(test->names[test->count], sizeof(test->names[test->count]), "%s", name);
    test->count++;
    test->last_offset = offset;
    return 0;
}

static int test_fuse_metadata_semantics(void)
{
    struct stat st;
    struct directory_test first = {.capacity = 1};
    struct directory_test rest = {.capacity = 3};

    virtual_size = 4096;
    if (dynblk_getattr(dynblk_path, &st) != 0 ||
        st.st_mode != (S_IFREG | 0644)) {
        fprintf(stderr, "virtual file permissions do not match writable behavior\n");
        return 1;
    }
    if (dynblk_readdir("/", &first, directory_filler, 0, NULL) != 0 ||
        first.count != 1 || strcmp(first.names[0], ".") != 0 || first.last_offset != 1) {
        fprintf(stderr, "readdir did not stop at a full buffer\n");
        return 1;
    }
    if (dynblk_readdir("/", &rest, directory_filler, first.last_offset, NULL) != 0 ||
        rest.count != 2 || strcmp(rest.names[0], "..") != 0 ||
        strcmp(rest.names[1], "virtual.dat") != 0) {
        fprintf(stderr, "readdir did not resume from its offset\n");
        return 1;
    }
    return 0;
}

static int test_segment_layout_validation(void)
{
    char path[16];
    int count;

    if (segment_path(path, sizeof(path), "changes", 12) != 0 ||
        strcmp(path, "changes.12") != 0 ||
        segment_path(path, 5, "changes", 12) == 0) {
        fprintf(stderr, "segment path validation failed\n");
        return 1;
    }
    if (calculate_file_count(100, 30, &count) != 0 || count != 4 ||
        calculate_file_count(MAX_SPLIT_FILES + 1, 1, &count) == 0 ||
        calculate_file_count(1, 0, &count) == 0) {
        fprintf(stderr, "segment count validation failed\n");
        return 1;
    }
    return 0;
}

static int test_safe_storage_open(void)
{
    char directory[] = "/tmp/dynblk-open-XXXXXX";
    char path[128];
    char link_path[128];
    bool created;
    FILE *file;

    if (mkdtemp(directory) == NULL)
        return 1;
    snprintf(path, sizeof(path), "%s/storage", directory);
    snprintf(link_path, sizeof(link_path), "%s/link", directory);

    errno = 0;
    file = open_storage(path, false, &created);
    if (file != NULL || errno != ENOENT || created) {
        fprintf(stderr, "missing committed storage was accepted\n");
        return 1;
    }
    file = open_storage(path, true, &created);
    if (file == NULL || !created) {
        fprintf(stderr, "new storage was not created safely\n");
        return 1;
    }
    fclose(file);
    if (symlink(path, link_path) != 0)
        return 1;
    file = open_storage(link_path, true, &created);
    if (file != NULL) {
        fprintf(stderr, "storage symlink was followed\n");
        fclose(file);
        return 1;
    }
    return 0;
}

static int test_storage_lock(void)
{
    char path[] = "/tmp/dynblk-lock-XXXXXX";
    int fd = mkstemp(path);
    FILE *file = fd < 0 ? NULL : fdopen(fd, "r+");
    pid_t child;
    int status;

    if (file == NULL || lock_storage(file) != 0)
        return 1;
    child = fork();
    if (child == 0) {
        FILE *other = fopen(path, "r+");
        if (other == NULL)
            _exit(2);
        _exit(lock_storage(other) == 0 ? 1 : 0);
    }
    if (child < 0 || waitpid(child, &status, 0) < 0) {
        fclose(file);
        return 1;
    }
    fclose(file);
    unlink(path);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "second process acquired storage lock\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s TEST\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "mount-options") == 0)
        return test_mount_options();
    if (strcmp(argv[1], "size-parsing") == 0)
        return test_size_parsing();
    if (strcmp(argv[1], "read-at-eof") == 0)
        return test_read_at_eof();
    if (strcmp(argv[1], "failed-write") == 0)
        return test_failed_write_is_not_published();
    if (strcmp(argv[1], "metadata-io") == 0)
        return test_metadata_io();
    if (strcmp(argv[1], "index-mapping") == 0)
        return test_index_mapping();
    if (strcmp(argv[1], "index-validation") == 0)
        return test_index_validation();
    if (strcmp(argv[1], "duplicate-index") == 0)
        return test_duplicate_index_validation();
    if (strcmp(argv[1], "allocator-recovery") == 0)
        return test_allocator_recovery();
    if (strcmp(argv[1], "fsync-barrier") == 0)
        return test_fsync_barrier();
    if (strcmp(argv[1], "truncate-semantics") == 0)
        return test_truncate_semantics();
    if (strcmp(argv[1], "fuse-metadata") == 0)
        return test_fuse_metadata_semantics();
    if (strcmp(argv[1], "segment-layout") == 0)
        return test_segment_layout_validation();
    if (strcmp(argv[1], "safe-open") == 0)
        return test_safe_storage_open();
    if (strcmp(argv[1], "storage-lock") == 0)
        return test_storage_lock();

    fprintf(stderr, "unknown test: %s\n", argv[1]);
    return 2;
}
