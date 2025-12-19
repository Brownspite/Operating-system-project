
// Build: gcc -O2 -std=c17 -Wall -Wextra -Werror mkfs_adder.c -o mkfs_adder
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>
#include <sys/stat.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12u

// CRC32 utilities
uint32_t CRC32_TAB[256];
static void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
static uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t inode_count;
    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks;
    uint64_t data_bitmap_start;
    uint64_t data_bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t data_region_start;
    uint64_t data_region_blocks;
    uint64_t root_inode;
    uint64_t mtime_epoch;
    uint32_t flags;
    uint32_t checksum;
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must be 116 bytes");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[DIRECT_MAX];
    uint32_t reserved_0;
    uint32_t reserved_1;
    uint32_t reserved_2;
    uint32_t proj_id;
    uint32_t uid16_gid16;
    uint64_t xattr_ptr;
    uint64_t inode_crc;
} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;
    uint8_t  type;
    char     name[58];
    uint8_t  checksum;
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

static uint32_t superblock_crc_finalize(superblock_t *sb) {
    uint32_t old = sb->checksum;
    sb->checksum = 0;
    uint32_t s = crc32((void *) sb, sizeof(superblock_t));
    sb->checksum = s ? s : old;
    return s;
}
static void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}
static void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

// bitmaps
static inline void bm_set(uint8_t* bm, uint64_t idx){
    bm[idx>>3] |= (uint8_t)(1u << (idx & 7u));
}
static inline void bm_clear(uint8_t* bm, uint64_t idx){
    bm[idx>>3] &= (uint8_t)~(1u << (idx & 7u));
}
static inline int bm_test(const uint8_t* bm, uint64_t idx){
    return (bm[idx>>3] >> (idx & 7u)) & 1u;
}

// CLI
typedef struct {
    const char* input;
    const char* output;
    const char* file;
} cli_t;

static void usage(const char* prog){
    fprintf(stderr, "Usage: %s --input in.img --output out.img --file path\n", prog);
}
static int parse_cli(int argc, char** argv, cli_t* cli){
    memset(cli, 0, sizeof(*cli));
    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i],"--input") && i+1<argc){ cli->input = argv[++i]; }
        else if (!strcmp(argv[i],"--output") && i+1<argc){ cli->output = argv[++i]; }
        else if (!strcmp(argv[i],"--file") && i+1<argc){ cli->file = argv[++i]; }
        else { usage(argv[0]); return -1; }
    }
    if (!cli->input || !cli->output || !cli->file){ usage(argv[0]); return -1; }
    return 0;
}

// read whole file into buffer
static int read_all(const char* path, uint8_t** buf, size_t* sz){
    FILE* f = fopen(path, "rb");
    if (!f){ perror("fopen input"); return -1; }
    if (fseeko(f, 0, SEEK_END)!=0){ perror("fseeko"); fclose(f); return -1; }
    off_t n = ftello(f);
    if (n < 0){ perror("ftello"); fclose(f); return -1; }
    if (fseeko(f, 0, SEEK_SET)!=0){ perror("fseeko"); fclose(f); return -1; }
    *buf = (uint8_t*)malloc((size_t)n);
    if (!*buf){ fprintf(stderr, "OOM\n"); fclose(f); return -1; }
    size_t r = fread(*buf, 1, (size_t)n, f);
    fclose(f);
    if (r != (size_t)n){ fprintf(stderr, "short read\n"); free(*buf); *buf=NULL; return -1; }
    *sz = (size_t)n;
    return 0;
}
static int write_all(const char* path, const uint8_t* buf, size_t sz){
    FILE* f = fopen(path, "wb");
    if (!f){ perror("fopen output"); return -1; }
    size_t w = fwrite(buf, 1, sz, f);
    fclose(f);
    if (w != sz){ fprintf(stderr, "short write\n"); return -1; }
    return 0;
}

int main(int argc, char** argv){
    cli_t cli;
    if (parse_cli(argc, argv, &cli)!=0) return 2;

    // Load image
    uint8_t* img = NULL; size_t img_sz = 0;
    if (read_all(cli.input, &img, &img_sz)!=0) return 3;
    if (img_sz % BS != 0){ fprintf(stderr, "invalid image size\n"); free(img); return 3; }
    uint64_t total_blocks = img_sz / BS;

    // Map superblock
    if (img_sz < BS){ fprintf(stderr, "image too small\n"); free(img); return 3; }
    superblock_t* sb = (superblock_t*)img;
    if (sb->magic != 0x4D565346u || sb->block_size != BS){
        fprintf(stderr, "bad superblock\n"); free(img); return 4;
    }
    // Locate areas
    uint64_t INODE_BM_START = sb->inode_bitmap_start;
    uint64_t DATA_BM_START  = sb->data_bitmap_start;
    uint64_t INODE_TBL_START= sb->inode_table_start;
    uint64_t INODE_TBL_BLOCKS= sb->inode_table_blocks;
    uint64_t DATA_REGION_START = sb->data_region_start;
    uint64_t DATA_REGION_BLOCKS= sb->data_region_blocks;
    uint64_t inode_count = sb->inode_count;

    // Pointers to bitmaps and table
    uint8_t* inode_bm = img + INODE_BM_START*BS;
    uint8_t* data_bm  = img + DATA_BM_START*BS;
    uint8_t* inode_tbl= img + INODE_TBL_START*BS;

    // Read file to add
    uint8_t* fbuf = NULL; size_t fsz = 0;
    if (read_all(cli.file, &fbuf, &fsz)!=0){ free(img); return 5; }

    // blocks needed
    uint64_t need_blocks = (fsz + BS - 1) / BS;
    if (need_blocks > DIRECT_MAX){
        fprintf(stderr, "file too large: needs %llu blocks, max %u\n",
            (unsigned long long)need_blocks, DIRECT_MAX);
        free(fbuf); free(img); return 6;
    }

    // Find free inode (first-fit), skipping none because bit 0 corresponds to inode #1 already set
    int64_t free_ino_idx = -1;
    for (uint64_t i=0;i<inode_count;i++){
        if (!bm_test(inode_bm, i)){ free_ino_idx = (int64_t)i; break; }
    }
    if (free_ino_idx < 0){
        fprintf(stderr, "no free inode\n"); free(fbuf); free(img); return 7;
    }
    uint32_t new_inode_no = (uint32_t)(free_ino_idx + 1); // 1-indexed externally

    // Find free data blocks
    uint32_t direct[DIRECT_MAX] = {0};
    uint64_t found = 0;
    for (uint64_t i=0;i<DATA_REGION_BLOCKS && found<need_blocks;i++){
        if (!bm_test(data_bm, i)){
            direct[found] = (uint32_t)(DATA_REGION_START + i); // absolute block no
            bm_set(data_bm, i);
            found++;
        }
    }
    if (found < need_blocks){
        fprintf(stderr, "no space for data blocks\n"); free(fbuf); free(img); return 8;
    }

    // Create inode
    inode_t node; memset(&node, 0, sizeof(node));
    node.mode = 0100000; // regular file
    node.links = 1;
    node.uid = 0; node.gid = 0;
    node.size_bytes = (uint64_t)fsz;
    node.atime = node.mtime = node.ctime = (uint64_t)time(NULL);
    for (unsigned i=0;i<DIRECT_MAX;i++) node.direct[i] = direct[i];
    inode_crc_finalize(&node);

    // Store inode into table at index free_ino_idx
    memcpy(inode_tbl + free_ino_idx*INODE_SIZE, &node, sizeof(node));

    // Write file data into data blocks
    for (uint64_t k=0;k<need_blocks;k++){
        uint64_t abs_block = direct[k];
        uint8_t* blk = img + abs_block*BS;
        size_t to_copy = (k == need_blocks-1) ? (fsz - k*BS) : BS;
        memset(blk, 0, BS);
        memcpy(blk, fbuf + k*BS, to_copy);
    }

    // Update inode bitmap
    bm_set(inode_bm, (uint64_t)free_ino_idx);

    // Update root directory: find first free dirent slot in its first data block
    inode_t* root = (inode_t*)(inode_tbl + 0*INODE_SIZE);
    uint32_t root_data_block0 = root->direct[0];
    if (root_data_block0 == 0){ fprintf(stderr, "invalid root data block\n"); free(fbuf); free(img); return 9; }
    uint8_t* root_blk = img + root_data_block0*BS;
    int placed = 0;
    for (int slot=0; slot < (int)(BS/sizeof(dirent64_t)); slot++){
        dirent64_t* de = (dirent64_t*)(root_blk + slot*sizeof(dirent64_t));
        if (de->inode_no == 0){
            dirent64_t nde; memset(&nde, 0, sizeof(nde));
            nde.inode_no = new_inode_no;
            nde.type = 1;
            // Place filename (basename). For simplicity, use provided name truncated.
            const char* base = strrchr(cli.file, '/');
#ifdef _WIN32
            const char* base2 = strrchr(cli.file, '\\');
            if (!base || (base2 && base2>base)) base = base2;
#endif
            base = base ? base+1 : cli.file;
            size_t nlen = strlen(base);
            if (nlen > 58) nlen = 58;
            memcpy(nde.name, base, nlen);
            dirent_checksum_finalize(&nde);
            *de = nde;
            placed = 1;
            break;
        }
    }
    if (!placed){
        fprintf(stderr, "root directory is full\n"); free(fbuf); free(img); return 10;
    }

    // Increase root links by 1 (per project spec)
    root->links += 1;
    inode_crc_finalize(root);

    // Optionally update superblock timestamp then checksum
    // sb->mtime_epoch = (uint64_t)time(NULL);
    // superblock_crc_finalize(sb); // only if fields changed
    (void)superblock_crc_finalize; // silence unused warning if not used
    crc32_init(); // ensure table was inited (not strictly needed for writes already done)

    // Write new image
    int rc = write_all(cli.output, img, img_sz);
    free(fbuf); free(img);
    if (rc!=0) return 11;

    fprintf(stderr, "mkfs_adder: added '%s' as inode #%u using %llu blocks\n",
        cli.file, new_inode_no, (unsigned long long)need_blocks);
    return 0;
}
