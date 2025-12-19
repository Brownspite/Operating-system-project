// Build: gcc -O2 -std=c17 -Wall -Wextra -Werror mkfs_builder.c -o mkfs_builder
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>

#define BS 4096u               // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12u

// ====== CRC32 utilities (from skeleton) ======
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

// ====== On-disk structures ======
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

// ====== Helpers from skeleton ======
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    // Compute CRC32 across the packed struct (<= 116 bytes), then store in checksum.
    // For compatibility with provided skeleton: set checksum=0 during compute.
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

// ====== Bit operations ======
static inline void bm_set(uint8_t* bm, uint64_t idx){
    bm[idx>>3] |= (uint8_t)(1u << (idx & 7u));
}
static inline int bm_test(const uint8_t* bm, uint64_t idx){
    return (bm[idx>>3] >> (idx & 7u)) & 1u;
}

// ====== IO helpers ======
static int write_block(FILE* f, uint64_t block_no, const void* buf){
    if (fseeko(f, (off_t)(block_no * (uint64_t)BS), SEEK_SET)!=0) return -1;
    size_t w = fwrite(buf, 1, BS, f);
    return (w==BS) ? 0 : -1;
}
static int write_blocks(FILE* f, uint64_t block_no, const void* buf, uint64_t count){
    if (fseeko(f, (off_t)(block_no * (uint64_t)BS), SEEK_SET)!=0) return -1;
    size_t w = fwrite(buf, 1, (size_t)(count*BS), f);
    return (w==count*BS) ? 0 : -1;
}

// ====== CLI parsing ======
typedef struct {
    const char* image;
    long size_kib;
    long inodes;
} cli_t;

static void usage(const char* prog){
    fprintf(stderr,
        "Usage: %s --image out.img --size-kib <180..4096> --inodes <128..512>\n",
        prog);
}

static int parse_cli(int argc, char** argv, cli_t* cli){
    memset(cli, 0, sizeof(*cli));
    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i],"--image") && i+1<argc){ cli->image = argv[++i]; }
        else if (!strcmp(argv[i],"--size-kib") && i+1<argc){ cli->size_kib = strtol(argv[++i], NULL, 10); }
        else if (!strcmp(argv[i],"--inodes") && i+1<argc){ cli->inodes = strtol(argv[++i], NULL, 10); }
        else { usage(argv[0]); return -1; }
    }
    if (!cli->image || cli->size_kib<180 || cli->size_kib>4096 || (cli->size_kib % 4)!=0 ||
        cli->inodes<128 || cli->inodes>512){
        usage(argv[0]);
        return -1;
    }
    return 0;
}

// ====== Main ======
int main(int argc, char** argv){
    cli_t cli;
    if (parse_cli(argc, argv, &cli)!=0) return 2;

    // Derived quantities
    uint64_t total_blocks = ((uint64_t)cli.size_kib * 1024ull) / BS;
    uint64_t inode_count = (uint64_t)cli.inodes;
    uint64_t inode_table_blocks = (inode_count * INODE_SIZE + (BS-1)) / BS;

    // Layout
    const uint64_t SUPER_START = 0;
    const uint64_t INODE_BM_START = 1;
    const uint64_t DATA_BM_START  = 2;
    const uint64_t INODE_TBL_START = 3;
    const uint64_t INODE_TBL_BLOCKS = inode_table_blocks;
    const uint64_t DATA_REGION_START = INODE_TBL_START + INODE_TBL_BLOCKS;
    if (DATA_REGION_START >= total_blocks){
        fprintf(stderr, "Invalid layout: not enough blocks for data region\n");
        return 3;
    }
    const uint64_t DATA_REGION_BLOCKS = total_blocks - DATA_REGION_START;

    // Buffers
    uint8_t* zero_block = calloc(1, BS);
    uint8_t* inode_bm = calloc(1, BS);
    uint8_t* data_bm = calloc(1, BS);
    uint8_t* inode_tbl = calloc(INODE_TBL_BLOCKS, BS);
    uint8_t* data_blk0 = calloc(1, BS);
    if (!zero_block || !inode_bm || !data_bm || !inode_tbl || !data_blk0){
        fprintf(stderr, "OOM\n"); return 4;
    }

    // Superblock
    superblock_t sb;
    memset(&sb, 0, sizeof(sb));
    sb.magic = 0x4D565346u;
    sb.version = 1;
    sb.block_size = BS;
    sb.total_blocks = total_blocks;
    sb.inode_count = inode_count;
    sb.inode_bitmap_start = INODE_BM_START;
    sb.inode_bitmap_blocks = 1;
    sb.data_bitmap_start = DATA_BM_START;
    sb.data_bitmap_blocks = 1;
    sb.inode_table_start = INODE_TBL_START;
    sb.inode_table_blocks = INODE_TBL_BLOCKS;
    sb.data_region_start = DATA_REGION_START;
    sb.data_region_blocks = DATA_REGION_BLOCKS;
    sb.root_inode = ROOT_INO;
    sb.mtime_epoch = (uint64_t)time(NULL);
    sb.flags = 0;

    // Root inode in inode table (index 0 => inode #1)
    inode_t root;
    memset(&root, 0, sizeof(root));
    root.mode = 0040000; // directory
    root.links = 2;      // '.' and '..'
    root.uid = 0; root.gid = 0;
    root.size_bytes = BS; // one block reserved
    root.atime = root.mtime = root.ctime = (uint64_t)time(NULL);
    for (unsigned i=0;i<DIRECT_MAX;i++) root.direct[i]=0;
    root.direct[0] = (uint32_t)DATA_REGION_START; // absolute block index of first data block

    // bitmaps: set inode #1 (bit0), data block0 (bit0) as used
    bm_set(inode_bm, 0); // inode #1 used
    bm_set(data_bm, 0);  // first data block used (for root dir)

    // Root directory data (block)
    dirent64_t de_dot, de_dotdot;
    memset(&de_dot, 0, sizeof(de_dot));
    de_dot.inode_no = ROOT_INO;
    de_dot.type = 2;
    memset(de_dot.name, 0, sizeof(de_dot.name));
    de_dot.name[0] = '.';
    dirent_checksum_finalize(&de_dot);

    memset(&de_dotdot, 0, sizeof(de_dotdot));
    de_dotdot.inode_no = ROOT_INO;
    de_dotdot.type = 2;
    memset(de_dotdot.name, 0, sizeof(de_dotdot.name));
    de_dotdot.name[0] = '.'; de_dotdot.name[1] = '.';
    dirent_checksum_finalize(&de_dotdot);

    memcpy(&data_blk0[0], &de_dot, sizeof(de_dot));
    memcpy(&data_blk0[64], &de_dotdot, sizeof(de_dotdot));
    // rest of block remains zero -> free dirent slots

    // Place root inode at index 0
    memcpy(inode_tbl + 0*INODE_SIZE, &root, sizeof(root));
    // finalize CRCs
    crc32_init();
    inode_crc_finalize((inode_t*)(inode_tbl + 0*INODE_SIZE));
    superblock_crc_finalize(&sb);

    // Create image and write structures
    FILE* f = fopen(cli.image, "wb");
    if (!f){ perror("fopen"); return 5; }

    // Pre-size file by writing zeros over all blocks
    for (uint64_t b=0;b<total_blocks;b++){
        if (fwrite(zero_block, 1, BS, f)!=BS){ perror("write"); fclose(f); return 6; }
    }

    // Write superblock
    if (write_block(f, SUPER_START, &sb)!=0){ perror("write super"); fclose(f); return 7; }
    // Write bitmaps
    if (write_block(f, INODE_BM_START, inode_bm)!=0){ perror("write inode bm"); fclose(f); return 8; }
    if (write_block(f, DATA_BM_START, data_bm)!=0){ perror("write data bm"); fclose(f); return 9; }
    // Write inode table
    if (write_blocks(f, INODE_TBL_START, inode_tbl, INODE_TBL_BLOCKS)!=0){ perror("write inode tbl"); fclose(f); return 10; }
    // Write first data block for root
    if (write_block(f, DATA_REGION_START, data_blk0)!=0){ perror("write root data"); fclose(f); return 11; }

    fclose(f);
    free(zero_block); free(inode_bm); free(data_bm); free(inode_tbl); free(data_blk0);
    fprintf(stderr, "mkfs_builder: created %s with %llu blocks (%lu KiB), %ld inodes\n",
        cli.image, (unsigned long long)total_blocks, (unsigned long)(cli.size_kib), cli.inodes);
    return 0;
}
