#include <stdarg.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/statvfs.h>
/* SPDX-License-Identifier: GPL-3.0-or-later
 * Bounded BSD mprotect and Mach self-port experiment. No guest instruction reads or patches.
 * Included after the inherited baseline's map/ptrace helpers.
 */
#include "native_ptrace_bridge.h"
#include "restartable_wire.h"
#include <asm/hwcap.h>
#include <elf.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <sys/random.h>
#include <time.h>
#include <openssl/sha.h>
_Static_assert(SYS_rt_sigreturn==139,"native AArch64 signal return ABI");
#include <darlingserver/rpc.h>
extern int __dserver_main_thread_socket_fd;

/* Per-thread cthread self as the platform selector would store it. The run is
 * single-threaded, so one word is the whole state. */
static uint64_t dispatch_cthread_self;
/* Patched-dyld v2 value word: the rewritten MRS stubs load the Darwin TSD base
 * from here instead of reading TPIDR_EL0, whose value the guest owns. Zero
 * means the image was not v2-patched, so nothing is written. */
static uint64_t dyld_tsd_value_addr;
/* Base address of the shared region this process created through BSD 536. The
 * experiment maps every cache mapping itself with the slide fixed at zero. */
static uint64_t dispatch_shared_region_base;
static bool dispatch_shared_region_mapped;
/* Tag passed to the callback for a call the kernel would answer ENOSYS. */
#define DISPATCH_ENOSYS_TAG 0x40000000u
#define DISPATCH_MACH_ABSTIME 0x20000003u

/* Read end of the tracee's owned fault-report pipe; -1 disables the probe. */
int dispatch_fault_fd = -1;
static int dispatch_read_fault(struct baseline_fault *r) {
    unsigned char *target=(unsigned char *)r;size_t done=0;
    while (done<sizeof *r) {
        ssize_t got=read(dispatch_fault_fd,target+done,sizeof *r-done);
        if (got<0 && errno==EINTR) continue;
        if (got<=0) return -1;
        done+=(size_t)got;
    }
    return 0;
}

enum { DISPATCH_LIMIT=4000, TOTAL_STOP_LIMIT=120000, CALLBACK_SIGNAL_LIMIT=512, PRIVATE_STACK_BYTES=1024*1024, HOST_MAP_LIMIT=64 };
enum dispatch_stage { D_ENTRY, D_SKIP_EXIT, D_SKIP_SIGNAL, D_CALLBACK };
struct callback_value { int64_t value; uint64_t error; };
static uintptr_t callback_stack_top;
/* Forked callbacks cannot publish state through their own statics, so the
 * request record goes to a fixed slot inside the shared callback stack area
 * and the tracer reads it with process_vm_readv. */
#define WORKQ_MAILBOX_MAGIC UINT64_C(0x57514d424f58)
static uintptr_t workq_mailbox;
static long native_page;
static struct map_record host_sources[HOST_MAP_LIMIT];
static size_t host_source_count;
static uint64_t original_host_tls[2];
static size_t original_host_tls_length;
static unsigned dispatch_completed, dispatch_stops, callback_signals, baseline_stops;
static uint64_t dispatch_site_pc;   /* guest pc of the syscall site under service */
static bool dispatch_ok;
static const char *dispatch_reason="not_started";
extern const unsigned char mprotect_completion_brk[];
__asm__(".text\n.p2align 2\n.global mprotect_completion_brk\n.type mprotect_completion_brk,%function\nmprotect_completion_brk:\n brk #0x4a2\n b mprotect_completion_brk\n.size mprotect_completion_brk,.-mprotect_completion_brk\n");

static void darwin_stat_blob(const struct stat *st,unsigned char *d) {
    uint32_t u32;uint16_t u16;uint64_t u64;memset(d,0,144);
    u32=(uint32_t)st->st_dev;memcpy(d+0,&u32,4);
    u16=(uint16_t)(st->st_mode&0xffff);memcpy(d+4,&u16,2);
    u16=(uint16_t)(st->st_nlink&0xffff);memcpy(d+6,&u16,2);
    u64=(uint64_t)st->st_ino;memcpy(d+8,&u64,8);
    u32=(uint32_t)st->st_uid;memcpy(d+16,&u32,4);
    u32=(uint32_t)st->st_gid;memcpy(d+20,&u32,4);
    u32=(uint32_t)st->st_rdev;memcpy(d+24,&u32,4);
    {   const struct timespec *ts[4]={&st->st_atim,&st->st_mtim,&st->st_ctim,&st->st_ctim};
        for (int i=0;i<4;++i){int64_t sec=(int64_t)ts[i]->tv_sec,nsec=(int64_t)ts[i]->tv_nsec;memcpy(d+32+16*i,&sec,8);memcpy(d+40+16*i,&nsec,8);} }
    {   int64_t size=(int64_t)st->st_size,blocks=(int64_t)st->st_blocks;memcpy(d+96,&size,8);memcpy(d+104,&blocks,8); }
    u32=(uint32_t)(st->st_blksize>0?st->st_blksize:4096);memcpy(d+112,&u32,4);
}
static int darwin_host_stat(const char *path,struct stat *st) {
    long r=syscall(SYS_newfstatat,AT_FDCWD,path,st,0);   /* raw: no glibc errno/TLS writes */
    return r<0?(int)-r:0;
}
static int darwin_open_flags(int f) {
    int l=f&3;
    if (f&0x4) l|=O_NONBLOCK;
    if (f&0x8) l|=O_APPEND;
    if (f&0x100) l|=O_NOFOLLOW;
    if (f&0x200) l|=O_CREAT;
    if (f&0x400) l|=O_TRUNC;
    if (f&0x800) l|=O_EXCL;
    if (f&0x20000) l|=O_NOCTTY;
    if (f&0x100000) l|=O_DIRECTORY;
    return l|O_CLOEXEC;
}
static uint32_t cache_be32(const unsigned char *p) {
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}

/* Deliberately scoped to the non-scattered SHA-256 ad-hoc CodeDirectory
 * format on the staged dyld caches. This verifies page integrity, not OS trust. */
static uint64_t cache_verified_coverage(const unsigned char *file,size_t size,size_t sigoff,size_t sigsize) {
    if (size<56 || memcmp(file,"dyld_v1 ",8) || sigoff>size || sigsize>size-sigoff || sigsize<12) return 0;
    uint64_t header_off,header_size;
    memcpy(&header_off,file+40,8);memcpy(&header_size,file+48,8);
    if (header_off!=sigoff || header_size!=sigsize || sigoff<56) return 0;
    const unsigned char *sig=file+sigoff;
    uint32_t bytes=cache_be32(sig+4),count=cache_be32(sig+8);
    if (cache_be32(sig)!=0xfade0cc0u || bytes<12 || bytes>sigsize || count>(bytes-12)/8) return 0;
    const unsigned char *cd=NULL;
    uint32_t available=0;
    for (uint32_t i=0;i<count;++i) {
        const unsigned char *entry=sig+12+8*i;
        if (cache_be32(entry)!=0) continue;
        uint32_t at=cache_be32(entry+4);
        if (cd || at<12+8*count || at>bytes || bytes-at<44) return 0;
        cd=sig+at;available=bytes-at;
    }
    if (!cd || cache_be32(cd)!=0xfade0c02u) return 0;
    uint32_t cdsize=cache_be32(cd+4),version=cache_be32(cd+8),flags=cache_be32(cd+12);
    uint32_t hash=cache_be32(cd+16),slots=cache_be32(cd+28),limit=cache_be32(cd+32);
    if (cdsize<44 || cdsize>available || !(flags&2) || hash>cdsize || hash<44 ||
        cd[36]!=SHA256_DIGEST_LENGTH || cd[37]!=2 || cd[39]!=14 || limit!=sigoff ||
        (version>=0x20100 && (cdsize<48 || cache_be32(cd+44)!=0)) ||
        slots!=((uint64_t)limit+0x3fff)/0x4000 || slots>(cdsize-hash)/SHA256_DIGEST_LENGTH) return 0;
    for (uint32_t i=0;i<slots;++i) {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        size_t start=(size_t)i*0x4000,n=limit-start;
        if (n>0x4000) n=0x4000;
        if (!SHA256(file+start,n,digest) || memcmp(digest,cd+hash+(size_t)i*sizeof digest,sizeof digest)) return 0;
    }
    return ((uint64_t)limit+0x3fff)&~UINT64_C(0x3fff);
}

static struct callback_value cache_fcntl_signature(int fd,uintptr_t arg) {
    if (!arg) return (struct callback_value){-1,EFAULT};
    uint64_t fields[3];memcpy(fields,(const void *)arg,sizeof fields);
    struct stat st;
    if (fstat(fd,&st)) return (struct callback_value){-1,(uint64_t)errno};
    if (fields[0]!=0 || fields[2]>40u*1024*1024 || !S_ISREG(st.st_mode) || st.st_size<56 ||
        (uint64_t)st.st_size>UINT32_MAX || fields[1]>(uint64_t)st.st_size ||
        fields[2]>(uint64_t)st.st_size-fields[1]) return (struct callback_value){-1,EINVAL};
    size_t size=(size_t)st.st_size;
    const unsigned char *file=mmap(NULL,size,PROT_READ,MAP_PRIVATE,fd,0);
    if (file==MAP_FAILED) return (struct callback_value){-1,(uint64_t)errno};
    uint64_t coverage=cache_verified_coverage(file,size,(size_t)fields[1],(size_t)fields[2]);
    if (munmap((void *)file,size)) return (struct callback_value){-1,(uint64_t)errno};
    if (!coverage) return (struct callback_value){-1,EINVAL};
    memcpy((void *)arg,&coverage,sizeof coverage);
    printf("{\"event\":\"guest_cache_signature\",\"fd\":%d,\"offset\":%llu,\"coverage_end\":%llu,\"page_hashes_verified\":true}\n",
        fd,(unsigned long long)fields[1],(unsigned long long)coverage);
    return (struct callback_value){0,0};
}

/* User-visible layouts from xnu osfmk/mach/shared_region.h and the syscall
 * wrapper in bsd/vm/vm_unix.c: one flat mappings array, split between the files
 * by each sf_mappings_count, all files sharing the single chosen slide. */
struct shared_file_np_user { int32_t fd; uint32_t mappings_count; uint32_t slide; };
struct shared_mapping_np_user { uint64_t address,size,file_offset,slide_size,slide_start; int32_t max_prot,init_prot; };

/* ARM64 dyld cache slide format v2. A zero address slide still requires
 * removing the chain links and restoring the pointer value. */
struct cache_slide_v2 {
    uint32_t version,page_size,starts_offset,starts_count,extras_offset,extras_count;
    uint64_t delta_mask,value_add;
};
_Static_assert(sizeof(struct cache_slide_v2)==40,"cache slide v2 header size");

static uint16_t cache_slide_entry(const unsigned char *table,uint32_t index) {
    uint16_t value;
    memcpy(&value,table+(size_t)index*sizeof value,sizeof value);
    return value;
}

static int cache_decode_v2(unsigned char *data,size_t size,const unsigned char *info,size_t info_size,uint64_t *count) {
    struct cache_slide_v2 h;
    if (info_size<sizeof h) return EINVAL;
    memcpy(&h,info,sizeof h);
    if (h.version!=2) return ENOTSUP;
    if ((h.page_size!=4096 && h.page_size!=16384) ||
        (uint64_t)h.page_size*h.starts_count!=size || !h.delta_mask ||
        h.starts_offset<sizeof h || h.starts_offset>info_size ||
        h.starts_count>(info_size-h.starts_offset)/2 || h.extras_offset>info_size ||
        h.extras_count>(info_size-h.extras_offset)/2 || (h.extras_count && h.extras_offset<sizeof h)) return EINVAL;
    unsigned shift=__builtin_ctzll(h.delta_mask);
    uint64_t normalized=h.delta_mask>>shift;
    if (shift<2 || (normalized&(normalized+1))) return EINVAL;
    const unsigned char *starts=info+h.starts_offset,*extras=info+h.extras_offset;
    for (uint32_t page=0;page<h.starts_count;++page) {
        uint16_t first=cache_slide_entry(starts,page);
        if (first==0x4000) continue;
        if (first&0x4000) return EINVAL;
        bool multi=(first&0x8000)!=0;
        uint32_t extra=first&0x3fff;
        unsigned char *page_data=data+(size_t)page*h.page_size;
        bool last;
        size_t walked=0;
        do {
            if (multi && extra>=h.extras_count) return EINVAL;
            uint16_t entry=multi?cache_slide_entry(extras,extra++):first;
            if (entry&0x4000) return EINVAL;
            last=!multi || (entry&0x8000);
            uint64_t pos=(entry&0x3fff)*UINT64_C(4);
            for (;;) {
                if (pos>h.page_size-sizeof(uint64_t) || ++walked>h.page_size/4) return EINVAL;
                uint64_t raw;
                memcpy(&raw,page_data+pos,sizeof raw);
                uint64_t next=(raw&h.delta_mask)>>(shift-2),value=raw&~h.delta_mask;
                if (value && __builtin_add_overflow(value,h.value_add,&value)) return EINVAL;
                memcpy(page_data+pos,&value,sizeof value);
                ++*count;
                if (!next) break;
                if (next>h.page_size-pos) return EINVAL;
                pos+=next;
            }
        } while (!last);
    }
    return 0;
}

/* BSD 536: map at the declared addresses, decode private data pages, and
 * publish the shared region only after every mapping succeeds. */
__attribute__((noinline)) static struct callback_value native_shared_region_map(uint64_t files_count,uint64_t files_ptr,uint64_t mappings_count,uint64_t mappings_ptr) {
    enum { MAX_FILES=64, MAX_MAPPINGS=256 };
    struct shared_file_np_user files[MAX_FILES];
    struct shared_mapping_np_user maps[MAX_MAPPINGS];
    size_t mapped=0,m=0;
    int err=EINVAL;
    uint64_t decoded=0,slid_maps=0;
    if (dispatch_shared_region_mapped || !files_ptr || !mappings_ptr || !files_count || files_count>MAX_FILES || !mappings_count || mappings_count>MAX_MAPPINGS)
        return (struct callback_value){-1,EINVAL};
    memcpy(files,(const void *)(uintptr_t)files_ptr,(size_t)files_count*sizeof files[0]);
    memcpy(maps,(const void *)(uintptr_t)mappings_ptr,(size_t)mappings_count*sizeof maps[0]);
    for (size_t f=0;f<files_count;++f) {
        if (files[f].mappings_count>mappings_count-m || (files[f].fd==-1 && files[f].mappings_count!=1)) { err=EINVAL;goto fail; }
        for (uint32_t i=0;i<files[f].mappings_count;++i,++m) {
            const struct shared_mapping_np_user *map=&maps[m];
            int prot=map->init_prot&7;
            int temp=files[f].fd==-1 ? PROT_READ|PROT_WRITE : prot;
            int flags=MAP_FIXED_NOREPLACE;
            if (!map->address || !map->size || map->size>UINT64_MAX-map->address ||
                ((prot&6)==6) || (map->slide_size && (files[f].fd<0 || (prot&PROT_EXEC)))) { err=EINVAL; goto fail; }
            if (files[f].fd==-1) flags|=MAP_PRIVATE|MAP_ANONYMOUS;
            /* Executable cache pages are private so a verified runtime
             * compatibility patch cannot write back to staged cache files. */
            else flags|=(map->slide_size || (map->max_prot&0x08) || (prot&(PROT_WRITE|PROT_EXEC)))?MAP_PRIVATE:MAP_SHARED;
            void *want=(void *)(uintptr_t)map->address;
            void *got=mmap(want,map->size,temp,flags,files[f].fd,files[f].fd==-1?0:(off_t)map->file_offset);
            err=0;
            if (got==MAP_FAILED) err=errno;
            else if (got!=want) { munmap(got,map->size);err=EEXIST; }
            else {
                ++mapped;
                if (files[f].fd==-1) {
                    /* For the copy-in mapping file_offset is a guest address. */
                    memcpy(got,(const void *)(uintptr_t)map->file_offset,map->size);
                    if (mprotect(got,map->size,prot)) err=errno;
                }
            }
            char line[448];
            int n=snprintf(line,sizeof line,"{\"event\":\"guest_shared_region_map\",\"file\":%zu,\"index\":%u,\"address\":%llu,\"size\":%llu,\"file_offset\":%llu,\"slide_start\":%llu,\"slide_size\":%llu,\"prot\":%d,\"max_prot\":%d,\"fd\":%d,\"result\":%d,\"errno\":%d}\n",
                f,i,(unsigned long long)map->address,(unsigned long long)map->size,(unsigned long long)map->file_offset,
                (unsigned long long)map->slide_start,(unsigned long long)map->slide_size,prot,map->max_prot,files[f].fd,err?-1:0,err);
            if (n>0&&n<(int)sizeof line) { ssize_t ig=write(1,line,(size_t)n); (void)ig; }
            if (err) goto fail;
        }
    }
    if (m!=mappings_count) { err=EINVAL; goto fail; }
    for (size_t j=0;j<mapped;++j) {
        const struct shared_mapping_np_user *map=&maps[j];
        if (!map->slide_size) continue;
        bool info_mapped=false;
        for (size_t k=0;k<mapped;++k) {
            const struct shared_mapping_np_user *meta=&maps[k];
            if (!meta->slide_size && (meta->init_prot&PROT_READ) && map->slide_start>=meta->address &&
                map->slide_start-meta->address<=meta->size && map->slide_size<=meta->size-(map->slide_start-meta->address)) { info_mapped=true;break; }
        }
        if (!info_mapped) { err=EINVAL;goto fail; }
        unsigned char *data=(void *)(uintptr_t)map->address;
        int prot=map->init_prot&7;
        if (mprotect(data,map->size,PROT_READ|PROT_WRITE)) { err=errno;goto fail; }
        err=cache_decode_v2(data,map->size,(const void *)(uintptr_t)map->slide_start,map->slide_size,&decoded);
        if (err) goto fail;
        if (mprotect(data,map->size,prot)) { err=errno;goto fail; }
        ++slid_maps;
    }
    dispatch_shared_region_base=maps[0].address;dispatch_shared_region_mapped=true;
    { char line[320];int n=snprintf(line,sizeof line,"{\"event\":\"guest_shared_region_committed\",\"base\":%llu,\"files\":%llu,\"mappings\":%zu,\"slide\":0,\"requested_max_slide\":%u,\"decoded_mappings\":%llu,\"decoded_pointers\":%llu}\n",
        (unsigned long long)dispatch_shared_region_base,(unsigned long long)files_count,mapped,files[0].slide,(unsigned long long)slid_maps,(unsigned long long)decoded);
      if (n>0&&n<(int)sizeof line) { ssize_t ig=write(1,line,(size_t)n); (void)ig; } }
    return (struct callback_value){0,0};
fail:
    while (mapped) {
        --mapped;
        munmap((void *)(uintptr_t)maps[mapped].address,maps[mapped].size);
    }
    return (struct callback_value){-1,(uint64_t)err};
}

#ifndef EXPERIMENT_REPLY_PORT
#define EXPERIMENT_REPLY_PORT 0
#endif
static uint32_t guest_task_self_name,guest_host_self_name,guest_experiment_reply_name;
static struct rr_table guest_restartable_ranges;
static bool guest_restartable_registered;

/* Darwin's sized pthread registration exchange, 56-byte arm64 ABI. */
struct __attribute__((packed)) guest_pthread_registration {
    uint64_t version,queue_offset,main_qos;
    uint32_t tsd_offset,return_offset,thread_port_offset;
    uint64_t stack_hint;
    uint32_t mutex_policy,joinable_bit,quantum_offset;
};
_Static_assert(sizeof(struct guest_pthread_registration)==56,"pthread registration layout");
static struct {
    uint64_t thread_start,workq_start;
    uint32_t pthread_size;
    struct guest_pthread_registration layout;
} guest_pthread;

#ifdef EXPERIMENT_PTHREAD_DISPATCHFUNC
struct workq_host_probe { int fd; uint64_t token; long tid; uint64_t entry, id, event[9], received_id; uint32_t entry_word; };
/* Preparation only: allocate and validate context without switching host TLS. */
/* The guest workqueue entry can only be instrumented from the tracer, not
 * from inside the traced process, so the callback records the request and
 * the controller arms the entry breakpoint. */
static uint64_t workq_pending_entry,workq_pending_id,workq_saved_word;
static bool workq_pending,workq_entry_armed,workq_entry_running;
#ifdef EXPERIMENT_THREADS
#define GUEST_THREAD_LIMIT 64
static pid_t guest_threads[GUEST_THREAD_LIMIT];
static size_t guest_thread_count;
#endif
static uintptr_t workq_stack_top;
static uint64_t workq_service_object;
static volatile int workq_service_requested;

static bool workq_entry_arm(pid_t child,uint64_t entry,uint64_t *saved) {
    uint64_t aligned=entry&~UINT64_C(7);unsigned shift=(unsigned)((entry-aligned)*8);
    errno=0;
    long old=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
    if (errno) return false;
    uint32_t word=(uint32_t)(((uint64_t)old)>>shift);
    if (word==UINT32_C(0xd4200020)) { *saved=word;return true; }
    uint64_t patched=(uint64_t)old^((uint64_t)(word^UINT32_C(0xd4200020))<<shift);
    if (ptrace(PTRACE_POKETEXT,child,(void *)(uintptr_t)aligned,(void *)(uintptr_t)patched)) return false;
    errno=0;
    long back=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
    if (errno || (uint64_t)back!=patched) return false;
    *saved=word;
    return true;
}

static uintptr_t workq_worker_stack_top,workq_worker_object;
static bool workq_worker_context_probe(void) {
    const size_t stack_size=512*1024, guard=16384;
    size_t pthread_size=guest_pthread.pthread_size,tsd=guest_pthread.layout.tsd_offset;
    if (pthread_size<sizeof(uint64_t) || pthread_size>65536 || tsd>pthread_size-sizeof(uint64_t)) return false;
    size_t object_size=(pthread_size+guard-1)&~(guard-1);
    size_t span=guard+stack_size+object_size;
    unsigned char *base=mmap(NULL,span,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (base==MAP_FAILED) return false;
    bool ok=false;
    if (!mprotect(base+guard,span-guard,PROT_READ|PROT_WRITE)) {
        unsigned char *object=base+guard+stack_size;
        uint64_t self=(uintptr_t)object,readback=0;
        memcpy(object+tsd,&self,sizeof self);
        struct iovec dst={&readback,sizeof readback},src={object+tsd,sizeof readback};
        ok=!(self&15) && syscall(SYS_process_vm_readv,getpid(),&dst,1,&src,1,0)==sizeof readback && readback==self;
        if (ok) { workq_worker_stack_top=(uintptr_t)(base+guard+stack_size)&~UINT64_C(15);workq_worker_object=self; }
    }
    return munmap(base,span)==0 && ok;
}
static void *workq_host_wait(void *opaque) {
    struct workq_host_probe *probe=opaque;
    struct pollfd p={probe->fd,POLLIN,0};
    probe->tid=syscall(SYS_gettid);
    if (poll(&p,1,500)>0 && (p.revents&POLLIN)) {
        uint64_t token;
        if (read(probe->fd,&token,sizeof token)==sizeof token) {
            probe->token=token;
            probe->received_id=probe->event[0];
            struct iovec dst={&probe->entry_word,sizeof probe->entry_word};
            struct iovec src={(void *)(uintptr_t)probe->entry,sizeof probe->entry_word};
            if (syscall(SYS_process_vm_readv,getpid(),&dst,1,&src,1,0)!=sizeof probe->entry_word)
                probe->entry_word=0;
        }
    }
    return NULL;
}
#endif

/* Callbacks for unimplemented Darwin calls run inside the guest process,
 * whose stdout is the guest's reserved fd 1. Route diagnostics to the
 * experiment's stdout through the parent's descriptor instead. */
static void host_event(const char *fmt, ...) {
    static int out=-1;
    if (out<0) {
        char path[64];
        snprintf(path,sizeof path,"/proc/%d/fd/1",(int)getppid());
        out=open(path,O_WRONLY|O_CLOEXEC);
        if (out<0) return;
    }
    char line[192];
    va_list args;
    va_start(args,fmt);
    int n=vsnprintf(line,sizeof line,fmt,args);
    va_end(args);
    if (n>0 && (size_t)n<sizeof line) (void)write(out,line,(size_t)(n<191?n:191));
}

static struct callback_value register_guest_pthread(uint64_t start,uint64_t workq,uint64_t size,uint64_t buffer,uint64_t bytes) {
    struct guest_pthread_registration layout;
    if (!start || !workq || guest_pthread.thread_start || size<sizeof(uint64_t) || size>UINT32_MAX ||
        !buffer || bytes!=sizeof layout) return (struct callback_value){-1,EINVAL};
    struct iovec local={&layout,sizeof layout},remote={(void *)(uintptr_t)buffer,sizeof layout};
    pid_t self=getpid();
    if (syscall(SYS_process_vm_readv,self,&local,1,&remote,1,0)!=sizeof layout) return (struct callback_value){-1,EFAULT};
    if (layout.version!=bytes || layout.tsd_offset>size-sizeof(uint64_t)) return (struct callback_value){-1,EINVAL};
    uint64_t max_slot=size-sizeof(uint64_t)-layout.tsd_offset;
    if (layout.queue_offset>max_slot || layout.return_offset>max_slot || layout.thread_port_offset>max_slot ||
        layout.quantum_offset>max_slot || layout.joinable_bit>=8*size) return (struct callback_value){-1,EINVAL};
    /* Unspecified QoS, no preferred stack address, default mutex policy.
     * Do not advertise bsdthreadctl, QoS or workqueue implementations. */
    layout.main_qos=0;layout.stack_hint=0;layout.mutex_policy=0;
    if (syscall(SYS_process_vm_writev,self,&local,1,&remote,1,0)!=sizeof layout) return (struct callback_value){-1,EFAULT};
    guest_pthread.thread_start=start;guest_pthread.workq_start=workq;
    guest_pthread.pthread_size=(uint32_t)size;guest_pthread.layout=layout;
    /* Diagnostic only: probe the next dependency without implementing workqueues. */
#ifdef EXPERIMENT_PTHREAD_DISPATCHFUNC
    unsigned features=UINT32_C(0x4000005e);
#else
    unsigned features=0u;
#endif
    printf("{\"event\":\"guest_pthread_feature_probe\",\"features\":%u}\n",features);
    return (struct callback_value){features,0};
}

static bool guest_port_construct_flags_supported(uint32_t options) {
#if EXPERIMENT_REPLY_PORT
    if (options==0x1000) return true; /* private backend; receive right only */
#endif
    return !(options&~UINT32_C(0x3ff));
}

/* launchd's __PAGEZERO covers the low 4 GiB, so the guest can never own a
 * mapping below this address. XNU never returns such an address either. */
#define GUEST_VM_FLOOR (UINT64_C(1)<<32)

static uint64_t guest_vm_allocation_size(uint64_t size) {
    const uint64_t mask=GUEST_PAGE_BYTES-1;
    return size && size<=UINT64_MAX-mask ? (size+mask)&~mask : 0;
}

static void *guest_vm_map_anywhere(uint64_t hint,size_t size,int prot,size_t alignment) {
    /* Linux mmap only guarantees host-page alignment. Trim the two edges
     * of one owned private reservation; never replace a neighboring mapping.
     * Anything below GUEST_VM_FLOOR is not addressable by the guest. */
    if (hint<GUEST_VM_FLOOR) hint=GUEST_VM_FLOOR;
    if (size>SIZE_MAX-alignment) { errno=ENOMEM;return MAP_FAILED; }
    size_t reserved=size+alignment;
    void *mapping=mmap((void *)(uintptr_t)hint,reserved,prot,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    if (mapping==MAP_FAILED) return MAP_FAILED;
    uintptr_t base=(uintptr_t)mapping;
    size_t head=(-base)&(alignment-1);
    size_t tail=reserved-head-size;
    if (base+head<hint) {
        munmap(mapping,reserved);
        errno=ENOMEM;return MAP_FAILED;
    }
    if (munmap((void *)(base+head+size),tail)) {
        int saved=errno;munmap(mapping,reserved);errno=saved;return MAP_FAILED;
    }
    if (head && munmap(mapping,head)) {
        int saved=errno;munmap(mapping,head+size);errno=saved;return MAP_FAILED;
    }
    return (void *)(base+head);
}

__attribute__((noinline)) static struct callback_value native_mprotect_callback(uint64_t operation,uint64_t address,uint64_t length,uint64_t protection,uint64_t argument4,uint64_t argument5,uint64_t argument6,uint64_t argument7) {
    if (operation==10) {
        /* mach_vm_allocate(task,&addr,size,flags): real mapping in this process,
         * address written back into the guest's own word. XNU ignores the input
         * address under VM_FLAGS_ANYWHERE, so libmalloc's `vm_addr = vm_page_size`
         * preload must not turn into a fixed low mapping request here. */
        const uint64_t allowed_flags=UINT64_C(0xff000001); /* VM tag + ANYWHERE */
        uint64_t *out=(uint64_t *)(uintptr_t)length;
        size_t bytes=guest_vm_allocation_size(protection);
        uint64_t flags=argument4;
        if (!bytes) return (struct callback_value){2,0};
        if (flags&~allowed_flags) return (struct callback_value){4,0};
        uint64_t hint=*out;
        bool anywhere=(flags&1)!=0;
        void *got;
        if (anywhere) {
            got=guest_vm_map_anywhere(hint,bytes,PROT_READ|PROT_WRITE,GUEST_PAGE_BYTES);
        } else {
            hint&=~(GUEST_PAGE_BYTES-1);
            if (!hint || hint<GUEST_VM_FLOOR) return (struct callback_value){1,0};
            got=mmap((void *)(uintptr_t)hint,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
        }
        if (got==MAP_FAILED) return (struct callback_value){(int64_t)(errno==EEXIST?2:3),0};
        if ((uintptr_t)got<GUEST_VM_FLOOR) { munmap(got,bytes);return (struct callback_value){3,0}; }
        *out=(uint64_t)(uintptr_t)got;
        { char line[320];int n=snprintf(line,sizeof line,"{\"event\":\"guest_vm_allocate\",\"kind\":\"allocate\",\"hint\":%llu,\"size\":%llu,\"flags\":%llu,\"anywhere\":%s,\"got\":%llu,\"plausible\":true}\n",(unsigned long long)hint,(unsigned long long)bytes,(unsigned long long)flags,anywhere?"true":"false",(unsigned long long)(uintptr_t)got);if(n>0&&n<(int)sizeof line){ssize_t ig=write(1,line,(size_t)n);(void)ig;} }
        return (struct callback_value){0,0};
    }
    if (operation==15) {
        /* XNU's direct self-task map trap only maps anonymous memory. This
         * subset excludes replacement, and executable pages. */
        const uint64_t allowed_flags=UINT64_C(0xff000001); /* VM tag + ANYWHERE */
        if (!guest_task_self_name || address!=guest_task_self_name) return (struct callback_value){0x10000003,0};
        size_t size=guest_vm_allocation_size(protection);
        if (!length || !size || (argument4 && (!(argument5&1) || argument4>=UINT64_C(1)<<30 || (argument4&(argument4+1)))) || (argument5&~allowed_flags) || (argument6&~UINT64_C(3))) return (struct callback_value){4,0};
        uint64_t hint;
        struct iovec local={&hint,sizeof hint},remote={(void *)(uintptr_t)length,sizeof hint};
        if (syscall(SYS_process_vm_readv,getpid(),&local,1,&remote,1,0)!=sizeof hint) return (struct callback_value){1,0};
        bool anywhere=argument5&1;
        printf("{\"event\":\"guest_mach_vm_map_input\",\"hint\":%" PRIu64 ",\"size\":%zu,\"flags\":%" PRIu64 ",\"prot\":%" PRIu64 "}\n",hint,size,argument5,argument6);
        /* XNU's vm_map_enter_mem_object truncates the input address. */
        hint&=~(GUEST_PAGE_BYTES-1);
        if ((!anywhere && !hint) || size>UINT64_MAX-hint) return (struct callback_value){4,0};
        void *mapped=anywhere ? guest_vm_map_anywhere(hint,size,(int)argument6,argument4>=GUEST_PAGE_BYTES ? argument4+1 : GUEST_PAGE_BYTES) :
            mmap((void *)(uintptr_t)hint,size,(int)argument6,MAP_ANONYMOUS|MAP_PRIVATE|MAP_FIXED_NOREPLACE,-1,0);
        if (mapped==MAP_FAILED) return (struct callback_value){3,0};
        uint64_t result=(uintptr_t)mapped;
        if ((!anywhere && result!=hint) || (anywhere && result<hint) || result<GUEST_VM_FLOOR) {
            munmap(mapped,size);
            return (struct callback_value){3,0};
        }
        local.iov_base=&result;
        if (syscall(SYS_process_vm_writev,getpid(),&local,1,&remote,1,0)!=sizeof result) {
            munmap(mapped,size);
            return (struct callback_value){1,0};
        }
        return (struct callback_value){0,0};
    }
    if (operation==12) return (struct callback_value){0,0};   /* vm_deallocate: no-op */
    if (operation==14) {                                     /* vm_protect(a1,&a2...) -> mprotect */
        int prot=(int)(argument4&7);
        if (mprotect((void *)(uintptr_t)length,(size_t)protection,prot)) return (struct callback_value){1,0};
        return (struct callback_value){0,0};
    }
    if (operation==18) {
        if (!guest_task_self_name || address!=guest_task_self_name) return (struct callback_value){0x10000003,0};
        if (length>UINT32_MAX || !length || length==guest_experiment_reply_name) return (struct callback_value){17,0};
        int status=dserver_rpc_explicit_mach_port_deallocate(__dserver_main_thread_socket_fd,(uint32_t)address,(uint32_t)length);
        if (!status && length==guest_host_self_name) guest_host_self_name=0;
        return status<0 ? (struct callback_value){0,(uint64_t)-(int64_t)status} : (struct callback_value){status,0};
    }
    if (operation==19) {
        /* The trap accepts only the current task and four 32-bit arguments. */
        if (!guest_task_self_name || (uint32_t)address!=guest_task_self_name)
            return (struct callback_value){0x10000003,0};
        uint32_t name=(uint32_t)length;
        int32_t right=(int32_t)(uint32_t)protection,delta=(int32_t)(uint32_t)argument4;
        int status=dserver_rpc_explicit_mach_port_mod_refs(__dserver_main_thread_socket_fd,
            guest_task_self_name,name,right,delta);
        if (!status && right==1 && delta==-1 && name==guest_experiment_reply_name)
            guest_experiment_reply_name=0;
        printf("{\"event\":\"guest_port_mod_refs\",\"name\":%u,\"right\":%d,\"delta\":%d,\"status\":%d}\n",name,right,delta,status);
        return status<0 ? (struct callback_value){0,(uint64_t)-(int64_t)status} : (struct callback_value){status,0};
    }
    if (operation==24) {
        if (!guest_task_self_name || address!=guest_task_self_name) return (struct callback_value){0x10000003,0};
        uint32_t options;
        struct iovec local={&options,sizeof options},remote={(void *)(uintptr_t)length,sizeof options};
        if (!argument4 || syscall(SYS_process_vm_readv,getpid(),&local,1,&remote,1,0)!=sizeof options) return (struct callback_value){1,0};
        printf("{\"event\":\"guest_port_construct_request\",\"options\":%u}\n",options);
        /* Do not let the older server silently drop newer port semantics. */
        if (!guest_port_construct_flags_supported(options)) return (struct callback_value){4,0};
        int status=dserver_rpc_explicit_mach_port_construct(__dserver_main_thread_socket_fd,(uint32_t)address,
            (void *)(uintptr_t)length,protection,(uint32_t *)(uintptr_t)argument4);
        if (!status && options==0x1000) {
            struct iovec out_iov={&guest_experiment_reply_name,sizeof guest_experiment_reply_name};
            struct iovec guest_iov={(void *)(uintptr_t)argument4,sizeof guest_experiment_reply_name};
            if (syscall(SYS_process_vm_readv,getpid(),&out_iov,1,&guest_iov,1,0)!=sizeof guest_experiment_reply_name)
                return (struct callback_value){0,EFAULT};
            uint32_t type=0;
            int queried=dserver_rpc_explicit_mach_port_type(__dserver_main_thread_socket_fd,(uint32_t)address,guest_experiment_reply_name,&type);
            /* Mach right type bits: send (16), receive (17), send-once (18). */
            if (queried || (type&UINT32_C(0x70000))!=UINT32_C(0x20000)) return (struct callback_value){0,EPROTO};
            printf("{\"event\":\"guest_reply_right_type\",\"name\":%u,\"type\":%u}\n",guest_experiment_reply_name,type);
        }
        return status<0 ? (struct callback_value){0,(uint64_t)-(int64_t)status} : (struct callback_value){status,0};
    }
    if (operation==47) {
        /* Bounded scalar kobject requests on rights already issued to the guest.
         * Do not forward Mach64 flags to the legacy 32-bit options ABI. */
        uint32_t send=(uint32_t)(protection>>32),recv=(uint32_t)argument7;
        uint32_t dest=(uint32_t)argument4,local=(uint32_t)(argument4>>32);
        uint32_t header[6]={(uint32_t)protection,send,dest,local,(uint32_t)argument5,(uint32_t)(argument5>>32)};
        /* The restartable-range MIG family is served here because the backend
         * registers nothing and cannot honour a PC reset. Registration is
         * validated with the kernel's own rules, stored, and answered with a
         * synthetic reply message in the guest's receive buffer. */
        if ((header[5]==8000 || header[5]==8001) && length==UINT64_C(0x200000003) &&
            header[0]==0x1513 && dest==guest_task_self_name && local &&
            local==guest_experiment_reply_name && argument6==((uint64_t)local<<32) &&
            !header[4] && send>=24 && send<=RR_PREFIX+RR_ENTRY*RR_LIMIT) {
            unsigned char payload[RR_PREFIX+RR_ENTRY*RR_LIMIT];
            struct iovec out={payload,send},in={(void *)(uintptr_t)address,send};
            if (syscall(SYS_process_vm_readv,getpid(),&out,1,&in,1,0)!=(ssize_t)send ||
                memcmp(payload,header,sizeof header)) return (struct callback_value){0x10000002,0};
            uint32_t retcode;
            if (header[5]==8000) {
                struct rr_table table;
                bool valid=send>=RR_PREFIX && rr_decode(payload,send,&table);
                if (!valid) retcode=4;                       /* KERN_INVALID_ARGUMENT */
                else if (guest_restartable_registered) retcode=46; /* KERN_NOT_SUPPORTED */
                else { guest_restartable_ranges=table; guest_restartable_registered=true; retcode=0; }
                char line[192];
                int n=snprintf(line,sizeof line,"{\"event\":\"guest_restartable_ranges_register\",\"count\":%u,\"valid\":%s,\"retcode\":%u}\n",
                    valid?table.count:0,valid?"true":"false",retcode);
                if (n>0 && (size_t)n<sizeof line) (void)write(STDOUT_FILENO,line,(size_t)n);
            } else {
                retcode=0;
                char line[128];
                int n=snprintf(line,sizeof line,"{\"event\":\"guest_restartable_ranges_synchronize\",\"registered\":%s}\n",
                    guest_restartable_registered?"true":"false");
                if (n>0 && (size_t)n<sizeof line) (void)write(STDOUT_FILENO,line,(size_t)n);
            }
            uint32_t reply[9]={UINT32_C(0x1200),36,0,(uint32_t)local,0,(uint32_t)header[5]+100,0,0,retcode};
            struct iovec rl={reply,sizeof reply},rg={(void *)(uintptr_t)address,sizeof reply};
            if (syscall(SYS_process_vm_writev,getpid(),&rl,1,&rg,1,0)!=sizeof reply)
                return (struct callback_value){0x10000002,0};
            return (struct callback_value){0,0};
        }
        bool clock_service=header[5]==206 && send==36;
        bool semaphore=header[5]==3418 && send==40;
        bool special_port=header[5]==3409 && send==36;
        bool port_reply=clock_service || semaphore || special_port;
        uint32_t expected_dest=(semaphore || special_port)?guest_task_self_name:guest_host_self_name;
        if (length!=UINT64_C(0x200000003) || header[0]!=0x1513 || !dest || dest!=expected_dest ||
            !local || local!=guest_experiment_reply_name || argument6!=((uint64_t)local<<32) || header[4] ||
            (!(header[5]==200 && send==40) && !port_reply) || recv<(port_reply?48u:36u) || recv>4096 || argument7>>32)
            return (struct callback_value){0x10000013,0};
        uint32_t resident[6],clock_id=0;
        struct iovec out_iov={resident,sizeof resident},guest_iov={(void *)(uintptr_t)address,sizeof resident};
        if (syscall(SYS_process_vm_readv,getpid(),&out_iov,1,&guest_iov,1,0)!=sizeof resident ||
            memcmp(header,resident,sizeof header)) return (struct callback_value){0x10000002,0};
        if (clock_service || special_port) {
            struct iovec dst={&clock_id,sizeof clock_id},src={(void *)(uintptr_t)(address+32),sizeof clock_id};
            if (syscall(SYS_process_vm_readv,getpid(),&dst,1,&src,1,0)!=sizeof clock_id)
                return (struct callback_value){0x10000002,0};
        }
        if (special_port && clock_id!=10) return (struct callback_value){0x10000013,0};
        int status=dserver_rpc_explicit_mach_msg_overwrite(__dserver_main_thread_socket_fd,
            (void *)(uintptr_t)address,3,send,recv,local,0,0,NULL);
        if (!status) {
            uint32_t reply[10];
            size_t bytes=port_reply?sizeof reply:9*sizeof(uint32_t);
            out_iov=(struct iovec){reply,bytes};guest_iov.iov_len=bytes;
            if (syscall(SYS_process_vm_readv,getpid(),&out_iov,1,&guest_iov,1,0)!=(ssize_t)bytes ||
                reply[5]!=header[5]+100 || reply[1]<36 || reply[1]>recv || reply[3]!=local)
                return (struct callback_value){0,EPROTO};
            bool complex=(reply[0]&UINT32_C(0x80000000))!=0;
            if (port_reply) {
                uint32_t type=0,port=0,mig_status=0;
                if (complex) {
                    if (reply[1]!=40 || reply[6]!=1 || (!reply[7] && !special_port) || (reply[9]>>16)!=17)
                        return (struct callback_value){0,EPROTO};
                    port=reply[7];
                    if (port && (dserver_rpc_explicit_mach_port_type(__dserver_main_thread_socket_fd,guest_task_self_name,port,&type) ||
                        (type&UINT32_C(0x70000))!=UINT32_C(0x10000))) return (struct callback_value){0,EPROTO};
                } else {
                    if (reply[1]!=36 || !reply[8]) return (struct callback_value){0,EPROTO};
                    mig_status=reply[8];
                }
                char event[256];
                int n=snprintf(event,sizeof event,"{\"event\":\"%s\",\"id\":%u,\"size\":%u,\"clock_id\":%u,\"local\":%u,\"send_right\":%u,\"port_type\":%u,\"mig_return\":%u}\n",
                    special_port?"guest_debug_special_port_reply":clock_service?"guest_clock_service_reply":"guest_semaphore_create_reply",reply[5],reply[1],clock_id,local,port,type,mig_status);
                if (n>0 && (size_t)n<sizeof event) (void)write(STDOUT_FILENO,event,(size_t)n);
            } else {
                if (complex) return (struct callback_value){0,EPROTO};
                {
                    char line[224];
                    int n=snprintf(line,sizeof line,"{\"event\":\"guest_host_info_reply\",\"id\":%u,\"size\":%u,\"local\":%u,\"mig_return\":%u,\"bits\":%u,\"remote\":%u}\n",
                        reply[5],reply[1],reply[3],reply[8],reply[0],reply[2]);
                    if (n>0 && (size_t)n<sizeof line) (void)write(STDOUT_FILENO,line,(size_t)n);
                }
            }
        }
        return status<0 ? (struct callback_value){0,(uint64_t)-(int64_t)status} : (struct callback_value){status,0};
    }
    if (operation==DISPATCH_MACH_ABSTIME) {
        /* Use host monotonic nanoseconds as guest ticks; trap 89 reports 1:1. */
        struct timespec ts;
        if (syscall(SYS_clock_gettime,CLOCK_MONOTONIC,&ts)) return (struct callback_value){0,(uint64_t)errno};
        if (ts.tv_sec<0 || ts.tv_nsec<0 || ts.tv_nsec>=1000000000L ||
            (uint64_t)ts.tv_sec>((uint64_t)INT64_MAX-(uint64_t)ts.tv_nsec)/1000000000u)
            return (struct callback_value){0,EOVERFLOW};
        return (struct callback_value){ts.tv_sec*INT64_C(1000000000)+ts.tv_nsec,0};
    }
    if (operation==89) {                      /* mach_timebase_info_trap(out) */
        uint32_t info[2]={1,1};
        struct iovec local={info,sizeof info},remote={(void *)(uintptr_t)address,sizeof info};
        if (syscall(SYS_process_vm_writev,getpid(),&local,1,&remote,1,0)!=sizeof info)
            return (struct callback_value){1,0};
        return (struct callback_value){0,0};
    }
    if (operation==5) {                      /* open(path,flags,mode) -> host fd */
        const char *guest=(const char *)(uintptr_t)address;char host[PATH_MAX];
        bool device=!strcmp(guest,"/dev/null"); /* Only expose the null device. */
        if ((size_t)snprintf(host,sizeof host,device?"%s":"%s%s",device?guest:guest_sysroot(),device?"":guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG};
        int fd=!strcmp(guest,"/dev/console") ? fcntl(STDERR_FILENO,F_DUPFD_CLOEXEC,3) : open(host,darwin_open_flags((int)length),(mode_t)protection);
        int error=fd<0?errno:0;
        printf("{\"event\":\"guest_open\",\"path\":\"%s\",\"fd\":%d,\"errno\":%d}\n",guest,fd<0?-1:fd,error);
        if (fd<0) return (struct callback_value){-1,(uint64_t)error};
        return (struct callback_value){fd,0};
    }
    if (operation==463) {                    /* openat(dirfd,path,flags,mode) */
        int dfd=(int)(int32_t)address;const char *guest=(const char *)(uintptr_t)length;char host[PATH_MAX];
        if (guest[0]=='/') { if ((size_t)snprintf(host,sizeof host,"%s%s",guest_sysroot(),guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG}; }
        else { if (dfd<0) return (struct callback_value){-1,(uint64_t)ENOENT}; if ((size_t)snprintf(host,sizeof host,"/proc/self/fd/%d/%s",dfd,guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG}; }
        int fd=open(host,darwin_open_flags((int)protection),(mode_t)argument4);
        printf("{\"event\":\"guest_open\",\"path\":\"%s\",\"fd\":%d,\"openat\":true}\n",guest,fd<0?-1:fd);
        if (fd<0) return (struct callback_value){-1,(uint64_t)errno};
        return (struct callback_value){fd,0};
    }
    if (operation==338) {                    /* stat64(path,ub) */
        const char *guest=(const char *)(uintptr_t)address;unsigned char *out=(unsigned char *)(uintptr_t)length;char host[PATH_MAX];
        if (!guest || !out) return (struct callback_value){-1,(uint64_t)EFAULT};
        if (!guest[0]) return (struct callback_value){-1,(uint64_t)ENOENT};
        if ((size_t)snprintf(host,sizeof host,"%s%s",guest_sysroot(),guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG};
        struct stat st;int se=darwin_host_stat(host,&st);
        if (se) { printf("{\"event\":\"guest_stat_fail\",\"path\":\"%s\",\"errno\":%d}\n",guest,se); return (struct callback_value){-1,(uint64_t)se}; }
        darwin_stat_blob(&st,out);
        printf("{\"event\":\"guest_stat\",\"path\":\"%s\",\"size\":%lld}\n",guest,(long long)st.st_size);
        return (struct callback_value){0,0};
    }
    if (operation==470) {                    /* fstatat64(dirfd,path,ub,flag) */
        int dfd=(int)(int32_t)address;const char *guest=(const char *)(uintptr_t)length;unsigned char *out=(unsigned char *)(uintptr_t)protection;char host[PATH_MAX];
        if (guest[0]=='/') { if ((size_t)snprintf(host,sizeof host,"%s%s",guest_sysroot(),guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG}; }
        else { if (dfd<0) return (struct callback_value){-1,(uint64_t)ENOENT}; if ((size_t)snprintf(host,sizeof host,"/proc/self/fd/%d/%s",dfd,guest)>=sizeof host) return (struct callback_value){-1,(uint64_t)ENAMETOOLONG}; }
        struct stat st;int se=darwin_host_stat(host,&st);
        if (se) return (struct callback_value){-1,(uint64_t)se};
        darwin_stat_blob(&st,out);
        return (struct callback_value){0,0};
    }
    if (operation==92) {                    /* fcntl */
        if (length==97) return cache_fcntl_signature((int)address,(uintptr_t)protection);
        return (struct callback_value){0,0}; /* existing experimental fallback */
    }
    if (operation==48) { return (struct callback_value){0,0}; }                                            /* sigprocmask */
    if (operation==6) { int rc=close((int)address); return (struct callback_value){rc?-1:0,rc?(uint64_t)errno:0}; }  /* close(fd) */
    if (operation==4) {                      /* write(fd,buf,count) */
        int fd=(int)address;const void *buf=(const void *)(uintptr_t)length;size_t n=(size_t)protection;
        ssize_t rc=write(fd,buf,n);
        if (rc<0) return (struct callback_value){-1,(uint64_t)errno};
        return (struct callback_value){(int64_t)rc,0};
    }
    if (operation==3 || operation==153) {    /* read / pread */
        ssize_t n=operation==153
            ? pread((int)address,(void *)(uintptr_t)length,(size_t)protection,(off_t)argument4)
            : read((int)address,(void *)(uintptr_t)length,(size_t)protection);
        if (n<0) return (struct callback_value){-1,(uint64_t)errno};
        return (struct callback_value){n,0};
    }
    if (operation==197) {                    /* mmap(addr,len,prot,flags,fd,off) */
        int prot=(int)(protection&7),df=(int)argument4;int fd=(int)argument5;off_t off=(off_t)argument6;
        int flags=df&(MAP_SHARED|MAP_PRIVATE|MAP_FIXED);          /* Darwin low flag bits match Linux */
        if (df&0x1000) flags|=MAP_ANONYMOUS;                      /* Darwin MAP_ANON */
        if (df&0x40) flags|=MAP_NORESERVE;                        /* Darwin MAP_NORESERVE */
        if (df&0x400) flags|=MAP_NORESERVE;                       /* Darwin MAP_NOCACHE: closest host behaviour */
        void *got=mmap((void *)(uintptr_t)address,(size_t)length,prot,flags,fd,off);
        if (got==MAP_FAILED) return (struct callback_value){-1,(uint64_t)errno};
        return (struct callback_value){(int64_t)(uintptr_t)got,0};
    }
    if (operation==189 || operation==339) {  /* fstat64(fd,buf) uses the Darwin inode64 layout */
        int fd=(int)address;unsigned char *out=(unsigned char *)(uintptr_t)length;
        struct stat st;if (fstat(fd,&st)) return (struct callback_value){-1,(uint64_t)errno};
        darwin_stat_blob(&st,out);
        printf("{\"event\":\"guest_fstat\",\"operation\":%llu,\"fd\":%d,\"size\":%lld,\"mode\":%u}\n",(unsigned long long)operation,fd,(long long)st.st_size,(unsigned)(st.st_mode&0xffff));
        return (struct callback_value){0,0};
    }
    if (operation==366) return register_guest_pthread(address,length,protection,argument4,argument5);
    if (operation==202) {                    /* sysctl(name,namelen,old,oldlenp,new,newlen) */
        const int *np=(const int *)(uintptr_t)address;int n0=np[0],n1=length>1?np[1]:0;
        unsigned char *oldp=(unsigned char *)(uintptr_t)protection;size_t *oldlen=(size_t *)(uintptr_t)argument4;
        static const char ostype[]="Darwin", osrel[]="22.5.0";
        static const char osver[]="Darwin Kernel Version 22.5.0: Thu Jun  8 22:22:22 PDT 2023; root:xnu-8796.121.2~5/RELEASE_ARM64_T8010";
        const void *src=NULL;size_t len=0;int64_t scalar=0;bool numeric=false;
        if (n0==0 && n1==1) { src=ostype;len=sizeof ostype; }
        else if (n0==0 && n1==2) { src=osrel;len=sizeof osrel; }
        else if (n0==0 && n1==3) { src=osver;len=sizeof osver; }
        else if (n0==6 && n1==24) { scalar=3221225472LL;numeric=true;len=sizeof scalar; }   /* 3 GiB */
        else if (n0==6 && n1==7) { scalar=16384;numeric=true;len=sizeof scalar; }           /* page size */
        else {   /* unknown name: report empty value, keep the chain alive */
            printf("{\"event\":\"guest_sysctl_unknown\",\"call\":%u,\"name0\":%d,\"name1\":%d}\n",dispatch_completed,n0,n1);
            if (oldlen) *oldlen=0;
            return (struct callback_value){0,0};
        }
        size_t want=oldlen?*oldlen:0;
        if (oldp && want) {
            size_t n=want<len?want:len;
            if (numeric) memcpy(oldp,&scalar,n); else memcpy(oldp,src,n);
            if (oldlen) *oldlen=len;
            printf("{\"event\":\"guest_sysctl_served\",\"call\":%u,\"name0\":%d,\"name1\":%d,\"bytes\":%zu,\"numeric\":%s}\n",dispatch_completed,n0,n1,n,boolean(numeric));
        }
        return (struct callback_value){0,0};
    }
    if (operation==20) {
        /* This guest task is the kernel's first process, so launchd must see
         * pid 1 exactly as XNU would report it. */
        printf("{\"event\":\"guest_getpid_served\",\"call\":%u,\"pc\":%" PRIu64 ",\"value\":1,\"host_pid\":%ld}\n",dispatch_completed,dispatch_site_pc,(long)getpid());
        return (struct callback_value){1,0};   /* BSD 20 getpid: kernel init task */
    }
    if (operation & DISPATCH_ENOSYS_TAG) {
        uint32_t num=operation&~DISPATCH_ENOSYS_TAG;
        static unsigned char dispatch_config[24];
        static bool dispatch_config_set;
        static int workq_wake_fd=-1;
        if (num==367) {
            if (!guest_pthread.workq_start || !dispatch_config_set)
                return (struct callback_value){-1,EINVAL};
            if (workq_wake_fd<0) {
                int fd=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
                if (fd<0) return (struct callback_value){-1,(uint64_t)errno};
                workq_wake_fd=fcntl(fd,F_DUPFD_CLOEXEC,256);
                int error=errno;
                close(fd);
                if (workq_wake_fd<0) return (struct callback_value){-1,(uint64_t)error};
            }
            host_event("{\"event\":\"guest_workq_wake_state_opened\"}\n");
            return (struct callback_value){0,0};
        }
        if (num==368 && address==0x400) {
            unsigned char incoming[sizeof dispatch_config];
            if (!guest_pthread.thread_start || protection!=sizeof incoming || argument4)
                return (struct callback_value){-1,EINVAL};
            struct iovec target={incoming,sizeof incoming},source={(void *)(uintptr_t)length,sizeof incoming};
            if (syscall(SYS_process_vm_readv,getpid(),&target,1,&source,1,0)!=sizeof incoming)
                return (struct callback_value){-1,EFAULT};
            memcpy(dispatch_config,incoming,sizeof incoming);
            dispatch_config_set=true;
            printf("{\"event\":\"guest_workq_dispatch_config\",\"bytes\":%zu}\n",sizeof dispatch_config);
            return (struct callback_value){0,0};
        }
#ifdef EXPERIMENT_PTHREAD_DISPATCHFUNC
        if (num==375) host_event("{\"event\":\"guest_kevent_id_args\",\"address\":%" PRIu64 ",\"length\":%" PRIu64 ",\"protection\":%" PRIu64 ",\"a4\":%" PRIu64 ",\"a5\":%" PRIu64 ",\"a6\":%" PRIu64 ",\"wake_fd\":%d}\n",address,length,protection,argument4,argument5,argument6,workq_wake_fd);
        if (num==375 && address && workq_wake_fd>=0 && protection==1 && argument4 && argument5==1) {
            struct { uint64_t id, change[9]; } pending;
            struct iovec dst={pending.change,sizeof pending.change},src={(void *)(uintptr_t)length,sizeof pending.change};
            if (syscall(SYS_process_vm_readv,getpid(),&dst,1,&src,1,0)!=sizeof pending.change)
                return (struct callback_value){-1,EFAULT};
            host_event("{\"event\":\"guest_workloop_gate_entered\"}\n");
            if (pending.change[0]!=address || (int16_t)pending.change[1]!=-17 ||
                (uint16_t)(pending.change[1]>>16)!=5 || (uint32_t)pending.change[3]!=0x111)
                return (struct callback_value){-1,EINVAL};
            host_event("{\"event\":\"guest_workloop_validated\"}\n");
            pending.id=address;
            struct workq_host_probe probe={.fd=workq_wake_fd,.entry=guest_pthread.workq_start,.id=pending.id};
            memcpy(probe.event,pending.change,sizeof probe.event);
            pthread_t waiter;
            int error=pthread_create(&waiter,NULL,workq_host_wait,&probe);
            if (error) return (struct callback_value){-1,(uint64_t)error};
            uint64_t token=1;
            ssize_t wrote=write(workq_wake_fd,&token,sizeof token);
            int write_error=errno;
            error=pthread_join(waiter,NULL);
            if (error) return (struct callback_value){-1,(uint64_t)error};
            if (wrote<0) return (struct callback_value){-1,(uint64_t)write_error};
            if (wrote!=sizeof token || probe.token!=token || probe.received_id!=probe.id || !probe.entry_word || probe.tid<=0 || probe.tid==syscall(SYS_gettid))
                return (struct callback_value){-1,EIO};
            host_event("{\"event\":\"guest_workloop_wake_probe\",\"id\":%" PRIu64 ",\"token\":%" PRIu64 ",\"guest_worker\":false}\n",pending.id,probe.token);
            if (!workq_worker_context_probe()) host_event("{\"event\":\"guest_worker_context_missing\"}\n");
            uint64_t record[5]={WORKQ_MAILBOX_MAGIC,guest_pthread.workq_start,pending.id,workq_worker_stack_top,workq_worker_object};
            memcpy((void *)workq_mailbox,record,sizeof record);
            bool context_ok=workq_worker_stack_top && workq_worker_object;
            host_event("{\"event\":\"guest_worker_context_probe\",\"ok\":%s,\"stack\":%" PRIu64 ",\"object\":%" PRIu64 "}\n",boolean(context_ok),(uint64_t)workq_worker_stack_top,workq_worker_object);
            if (!context_ok) return (struct callback_value){-1,EIO};
            /* No worker consumes this yet; don't acknowledge the request. */
            return (struct callback_value){-1,ENOTSUP};
        }
#endif
        if (num==374 && (uint32_t)address==UINT32_MAX && workq_wake_fd>=0 &&
            protection==1 && !argument6) {
            /* Experimental registration only; no worker or delivery yet. */
            uint64_t change[9];
            static uint64_t registered_user_event[9];
            struct iovec dst={change,sizeof change},src={(void *)(uintptr_t)length,sizeof change};
            if (syscall(SYS_process_vm_readv,getpid(),&dst,1,&src,1,0)!=sizeof change)
                return (struct callback_value){-1,EFAULT};
#ifdef EXPERIMENT_PTHREAD_DISPATCHFUNC
            /* Store guest registrations independently; this trial does not
             * claim a memory pressure producer or event delivery backend. */
            static volatile uint64_t memory_subscription[9];
            if ((int16_t)change[1]==-14 && (uint16_t)(change[1]>>16)==0x185 && !change[0] && argument4 && argument5==16) {
                for (unsigned i=0;i<9;++i) memory_subscription[i]=change[i];
                printf("{\"event\":\"guest_memstatus_subscription_stored\",\"fflags\":%u}\n",(unsigned)(uint32_t)memory_subscription[3]);
                return (struct callback_value){0,0};
            }
#endif
            if (argument4 || argument5 || (int16_t)change[1]!=-10 || (uint16_t)(change[1]>>16)!=0x21 || change[3])
                return (struct callback_value){-1,ENOTSUP};
            if (registered_user_event[1] && registered_user_event[0]!=change[0])
                return (struct callback_value){-1,ENOTSUP};
            memcpy(registered_user_event,change,sizeof change);
            return (struct callback_value){0,0};
        }
        if (num==367 || num==368 || num==478) {
            printf("{\"event\":\"guest_workqueue_dependency\",\"number\":%u,\"command\":%" PRIu64 "}\n",num,address);
        }
        if ((num==157 || num==345) && !strcmp((const char *)(uintptr_t)address,"/")) {
            struct statvfs host;
            if (statvfs(guest_sysroot(),&host)) return (struct callback_value){-1,(uint64_t)errno};
            /* Darwin 64-bit inode statfs ABI, from public sys/mount.h. */
            struct {
                uint32_t block_size; int32_t io_size;
                uint64_t blocks, free_blocks, available, files, free_files;
                int32_t fsid[2]; uint32_t owner, type, flags, subtype;
                char fs_name[16], mounted_on[1024], mounted_from[1024];
                uint32_t extended_flags, reserved[7];
            } out={0};
            _Static_assert(sizeof out==2168,"Darwin statfs ABI size");
            out.block_size=host.f_frsize?host.f_frsize:host.f_bsize;
            out.io_size=host.f_bsize;
            out.blocks=host.f_blocks;out.free_blocks=host.f_bfree;out.available=host.f_bavail;
            out.files=host.f_files;out.free_files=host.f_ffree;
            out.flags=(host.f_flag&ST_RDONLY)?1u:0u;
            memcpy(out.mounted_on,"/",2);
            struct iovec src={&out,sizeof out},dst={(void *)(uintptr_t)length,sizeof out};
            if (syscall(SYS_process_vm_writev,getpid(),&src,1,&dst,1,0)!=sizeof out)
                return (struct callback_value){-1,EFAULT};
            printf("{\"event\":\"guest_root_statfs\",\"number\":%u,\"block_size\":%u}\n",num,out.block_size);
            return (struct callback_value){0,0};
        }

        /* Extracted guest root has no native APFS device ioctl implementation. */
        if (num==242 && length==UINT64_C(0x40084a6a) && !strcmp((const char *)(uintptr_t)address,"/")) {
            puts("{\"event\":\"guest_root_fsctl_unsupported\"}");
            return (struct callback_value){-1,ENOTTY};
        }
        if (num==12 || num==61) {   /* chdir/chroot: record the requested path */
            const char *gp=(const char *)(uintptr_t)address;char buf[200];size_t i=0;
            for (;i+1<sizeof buf && gp[i];++i) { char c=gp[i]; buf[i]=(c>=32&&c<127)?c:'?'; }
            buf[i]=0;
            printf("{\"event\":\"guest_path_request\",\"call\":%u,\"number\":%u,\"path\":\"%s\"}\n",dispatch_completed,num,buf);
        } else if (num==202) {      /* sysctl(name,namelen,...) */
            const int *np=(const int *)(uintptr_t)address;
            printf("{\"event\":\"guest_sysctl_request\",\"call\":%u,\"namelen\":%llu,\"name0\":%d,\"name1\":%d}\n",dispatch_completed,(unsigned long long)length,np[0],length>1?np[1]:-1);
        }
        /* XNU answers nosys/enosys for excluded numbers; mirror that exactly. */
        return (struct callback_value){-1,(uint64_t)ENOSYS};
    }
    static bool map_with_linking_closed;
    if (operation==550) {
        /* No map-with-linking pager; reject with the XNU error once closed. */
        return (struct callback_value){-1,map_with_linking_closed?EINVAL:ENOSYS};
    }
    if (operation==294) {
        /* XNU's DYLD_VM_END_MWL is a command, never a copyout address. */
        if (address==UINT64_MAX) {
            map_with_linking_closed=true;
            return (struct callback_value){0,0};
        }
        if (!dispatch_shared_region_mapped) return (struct callback_value){-1,(uint64_t)EINVAL};
        if (address) memcpy((void *)(uintptr_t)address,&dispatch_shared_region_base,sizeof dispatch_shared_region_base);
        return (struct callback_value){0,0};
    }
    if (operation==536) {                    /* shared_region_map_and_slide_2_np */
        return native_shared_region_map(address,length,protection,argument4);
    }
    if (operation==500) {
        /* BSD 500 getentropy(buffer,size): real host entropy, real return. */
        if (getentropy((void *)(uintptr_t)address,(size_t)length)) return (struct callback_value){-1,(uint64_t)errno};
        return (struct callback_value){0,0};
    }
    if (operation==372) {
        long tid=syscall(SYS_gettid);
        return (struct callback_value){tid,tid<0?(uint64_t)errno:0};
    }
    if (operation!=74) {
        uint32_t port=0;int status;
        if (__dserver_main_thread_socket_fd<0) return (struct callback_value){0,1};
        switch (operation) {
            case 26:status=dserver_rpc_explicit_mach_reply_port(__dserver_main_thread_socket_fd,&port);break;
            case 27:status=dserver_rpc_explicit_thread_self_trap(__dserver_main_thread_socket_fd,&port);break;
            case 28:
                status=dserver_rpc_explicit_task_self_trap(__dserver_main_thread_socket_fd,&port);
                if (!status && port) guest_task_self_name=port;
                break;
            case 29:
                status=dserver_rpc_explicit_host_self_trap(__dserver_main_thread_socket_fd,&port);
                if (!status && port) guest_host_self_name=port;
                break;
            default:return (struct callback_value){0,1};
        }
        return (struct callback_value){port,(uint64_t)(int64_t)status};
    }
    /* This runs in the tracee with its original host TLS and a private stack.
     * The actual libc call changes that tracee's address space, never the tracer's. */
    int value=mprotect((void *)(uintptr_t)address,(size_t)length,(int)protection);
    int saved=value<0 ? errno : 0;
    return (struct callback_value){value,(uint64_t)saved};
}
/* Platform selector body, run inside the tracee like the mprotect callback.
 * XNU's platform_syscall() keys on x3 (passed here as code). */
__attribute__((noinline)) static struct callback_value native_platform_callback(uint64_t code,uint64_t argument) {
    if ((uint32_t)code==2) { dispatch_cthread_self=argument; baseline_tsd_slot=argument; }
    uint64_t result=(uint32_t)code==3?baseline_tsd_slot:argument;
    return (struct callback_value){(int64_t)result,0};
}
static int dispatch_regset(pid_t child,enum __ptrace_request operation,unsigned note,void *data,size_t bytes) {
    struct iovec io={data,bytes};
    if (ptrace(operation,child,(void *)(uintptr_t)note,&io)) return -1;
    if (io.iov_len!=bytes) { errno=EPROTO; return -1; }
    return 0;
}
static int dispatch_tls(pid_t child,uint64_t data[2],size_t *bytes) {
    struct iovec io={data,16};
    memset(data,0,16);
    if (ptrace(PTRACE_GETREGSET,child,(void *)NT_ARM_TLS,&io)) return -1;
    if (io.iov_len!=8 && io.iov_len!=16) { errno=EPROTO; return -1; }
    *bytes=io.iov_len;
    return 0;
}
/* The guest may change TPIDR_EL0 while running cache code. Owned callbacks
 * still need the original Linux TLS; restore the exact guest value on exit.
 * Do not attempt to set the second regset word. */
static int dispatch_switch_tls(pid_t child,const uint64_t wanted[2],size_t bytes) {
    uint64_t word=wanted[0],actual[2];size_t length;
    if (dispatch_regset(child,PTRACE_SETREGSET,NT_ARM_TLS,&word,sizeof word) ||
        dispatch_tls(child,actual,&length) || length!=bytes || memcmp(actual,wanted,bytes)) { errno=EPROTO;return -1; }
    return 0;
}
/* Write the guest TSD base into the v2-patched dyld value word and read it back.
 * The guest owns TPIDR_EL0 (Darwin semantics: it holds the pthread pointer), so
 * the stubs cannot read it through host TLS any more; this word is the single
 * channel they use, and only this tracer writes it. */
static int dyld_tsd_value_update(pid_t child,uint64_t value) {
    if (!dyld_tsd_value_addr) return 0;
    errno=0;
    if (ptrace(PTRACE_POKEDATA,child,(void *)(uintptr_t)dyld_tsd_value_addr,(void *)(uintptr_t)value)) return -1;
    errno=0;
    long back=ptrace(PTRACE_PEEKDATA,child,(void *)(uintptr_t)dyld_tsd_value_addr,NULL);
    if (errno || (uint64_t)back!=value) { errno=EPROTO; return -1; }
    printf("{\"event\":\"dyld_tsd_value_refreshed\",\"call\":%u,\"at\":%" PRIu64 ",\"value\":%" PRIu64 ",\"readback\":%" PRIu64 "}\n",
        dispatch_completed,dyld_tsd_value_addr,value,(uint64_t)back);
    return 0;
}
static void dispatch_frame(const char *name,const struct user_pt_regs *r) {
    printf("{\"event\":\"dispatch_frame\",\"name\":\"%s\",\"call\":%u,\"x\":[",name,dispatch_completed);
    for (unsigned i=0;i<31;++i) printf("%s%" PRIu64,i?",":"",(uint64_t)r->regs[i]);
    printf("],\"sp\":%" PRIu64 ",\"pc\":%" PRIu64 ",\"pstate\":%" PRIu64 "}\n",(uint64_t)r->sp,(uint64_t)r->pc,(uint64_t)r->pstate);
}
static void dispatch_fp(const char *name,const struct user_fpsimd_state *fp) {
    printf("{\"event\":\"dispatch_fpsimd\",\"name\":\"%s\",\"call\":%u,\"vectors_hex\":\"",name,dispatch_completed);
    const unsigned char *bytes=(const unsigned char *)fp->vregs;
    for (unsigned i=0;i<512;++i) printf("%02x",bytes[i]);
    printf("\",\"fpcr\":%u,\"fpsr\":%u}\n",fp->fpcr,fp->fpsr);
}
static int read_map_records(pid_t child,struct map_record *maps,size_t capacity,size_t *count,const char *save_name) {
    char path[64],line[4096];
    if (proc_path(path,sizeof(path),child,"maps")) return -1;
    FILE *input=fopen(path,"r"),*output=NULL;
    if (!input) return -1;
    if (save_name) { int fd=open(save_name,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600); if (fd<0) { fclose(input); return -1; } output=fdopen(fd,"w"); if (!output) { close(fd); fclose(input); return -1; } }
    size_t total=0; int result=-1; *count=0;
    while (fgets(line,sizeof(line),input)) {
        total+=strlen(line);
        if (total>=MAP_LIMIT || !strchr(line,'\n') || *count>=capacity) { errno=E2BIG; goto done; }
        if (output && fputs(line,output)<0) goto done;
        if (parse_map(line,&maps[*count])) goto done;
        ++*count;
    }
    if (ferror(input) || !*count) goto done;
    result=0;
done:;
    int saved=errno;
    if (fclose(input)) result=-1;
    if (output && fclose(output)) result=-1;
    errno=saved;return result;
}
static bool same_map(const struct map_record *a,const struct map_record *b) {
    return a->low==b->low && a->high==b->high && a->offset==b->offset && a->inode==b->inode && a->dev_major==b->dev_major && a->dev_minor==b->dev_minor && !memcmp(a->permissions,b->permissions,4);
}
static int prepare_callback(void) {
    unsigned long h=getauxval(AT_HWCAP),h2=getauxval(AT_HWCAP2);
    if (h&HWCAP_SVE) { errno=ENOTSUP; return -1; }
#ifdef HWCAP2_SME
    if (h2&HWCAP2_SME) { errno=ENOTSUP; return -1; }
#else
    (void)h2;
#endif
    native_page=sysconf(_SC_PAGESIZE);
    if (native_page<=0 || PRIVATE_STACK_BYTES%(size_t)native_page) { errno=EINVAL; return -1; }
    void *stack=mmap(NULL,PRIVATE_STACK_BYTES+2*(size_t)native_page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (stack==MAP_FAILED || mprotect((char *)stack+native_page,PRIVATE_STACK_BYTES,PROT_READ|PROT_WRITE)) return -1;
    callback_stack_top=(uintptr_t)stack+native_page+PRIVATE_STACK_BYTES;
    workq_mailbox=(uintptr_t)stack+native_page+0x2000;
    struct map_record maps[512];size_t count;
    if (read_map_records(getpid(),maps,512,&count,NULL)) return -1;
    for (size_t i=0;i<count;++i) if (readable_executable(&maps[i]) && maps[i].permissions[1]=='-' && maps[i].inode) {
        if (host_source_count>=HOST_MAP_LIMIT) { errno=E2BIG; return -1; }
        host_sources[host_source_count++]=maps[i];
    }
    return 0;
}
static int authenticate_host_pc(pid_t child,uint64_t pc) {
    struct map_record maps[512];size_t count;
    if (read_map_records(child,maps,512,&count,NULL)) return -1;
    for (size_t i=0;i<count;++i) if (contains(&maps[i],pc,1)) {
        for (size_t j=0;j<host_source_count;++j) if (same_map(&maps[i],&host_sources[j])) return 0;
        break;
    }
    errno=EPROTO;return -1;
}
static struct stat trusted_cache_files[64];
static size_t trusted_cache_count;
static struct map_record guest_cache_text[256];
static size_t guest_cache_text_count;

/* Load identities from the runner's staged cache directory, not guest output. */
static int prepare_cache_sources(const char *main_path) {
    const char *slash=strrchr(main_path,'/');
    if (!slash) { errno=EINVAL;return -1; }
    char path[PATH_MAX];
    int n=snprintf(path,sizeof path,"%.*s/../System/Library/Caches/com.apple.dyld",(int)(slash-main_path),main_path);
    if (n<0 || (size_t)n>=sizeof path) { errno=ENAMETOOLONG;return -1; }
    DIR *dir=opendir(path);
    if (!dir) return -1;
    int error=0;
    for (;;) {
        errno=0;
        struct dirent *de=readdir(dir);
        if (!de) { error=errno;break; }
        static const char prefix[]="dyld_shared_cache_arm64";
        if (strncmp(de->d_name,prefix,sizeof prefix-1) || (de->d_name[sizeof prefix-1] && de->d_name[sizeof prefix-1]!='.')) continue;
        if (trusted_cache_count==sizeof trusted_cache_files/sizeof trusted_cache_files[0]) { error=E2BIG;break; }
        struct stat *st=&trusted_cache_files[trusted_cache_count];
        if (fstatat(dirfd(dir),de->d_name,st,AT_SYMLINK_NOFOLLOW)) { error=errno;break; }
        if (!S_ISREG(st->st_mode) || !st->st_ino) { error=EINVAL;break; }
        ++trusted_cache_count;
    }
    if (closedir(dir) && !error) error=errno;
    if (!error && !trusted_cache_count) error=ENOENT;
    if (error) { errno=error;return -1; }
    return 0;
}

static int record_guest_cache_text(pid_t child,uint64_t mappings_ptr,uint64_t mapping_count) {
    struct map_record maps[512];size_t count;
    if (!mapping_count || mapping_count>sizeof guest_cache_text/sizeof guest_cache_text[0] ||
        mappings_ptr>UINT64_MAX-mapping_count*sizeof(struct shared_mapping_np_user)) { errno=EINVAL;return -1; }
    if (read_map_records(child,maps,512,&count,NULL)) return -1;
    for (size_t i=0;i<mapping_count;++i) {
        struct shared_mapping_np_user requested;
        unsigned char *bytes=(void *)&requested;
        for (size_t k=0;k<sizeof requested;k+=sizeof(long)) {
            errno=0;
            long word=ptrace(PTRACE_PEEKDATA,child,(void *)(uintptr_t)(mappings_ptr+i*sizeof requested+k),NULL);
            if (word==-1 && errno) return -1;
            memcpy(bytes+k,&word,sizeof word);
        }
        if (!(requested.init_prot&PROT_EXEC)) continue;
        bool verified=false;
        for (size_t j=0;j<count && !verified;++j) {
            if (!readable_executable(&maps[j]) || maps[j].permissions[1]!='-' || maps[j].low!=requested.address ||
                maps[j].high-maps[j].low!=requested.size || maps[j].offset!=requested.file_offset) continue;
            for (size_t k=0;k<trusted_cache_count;++k) if (file_matches(&maps[j],&trusted_cache_files[k])) {
                guest_cache_text[guest_cache_text_count++]=maps[j];
                verified=true;
                break;
            }
        }
        if (!verified) { errno=EPROTO;return -1; }
    }
    printf("{\"event\":\"guest_cache_text_verified\",\"mappings\":%zu}\n",guest_cache_text_count);
    if (!guest_cache_text_count) { errno=EPROTO;return -1; }
    return 0;
}

/* 20F66 arm64, independently matched by VM address, file offset and the
 * full instruction pair. Linux's TPIDRRO_EL0 is zero; in this guest path
 * TPIDR_EL0 already contains the guest TSD base (confirmed at trap 15). */
static int patch_guest_cache_tsd(pid_t child,bool after_pthread_register) {
    static const struct { uint64_t pc,offset,expected; } sites[]={
        { UINT64_C(0x1d0cd7114),UINT64_C(0x6b4b114),UINT64_C(0xd53bd068f9037d0a) },
        { UINT64_C(0x1c185386c),UINT64_C(0x520f86c),UINT64_C(0xd53bd0739100c3fd) },
        { UINT64_C(0x1c1854b38),UINT64_C(0x5210b38),UINT64_C(0xf9400508d53bd068) },
        { UINT64_C(0x1d0c3d57c),UINT64_C(0x6ab157c),UINT64_C(0xd53bd069d2800008) },
        { UINT64_C(0x1d0c3c14c),UINT64_C(0x6ab014c),UINT64_C(0xd53bd06952800008) },
        { UINT64_C(0x1d0c3c18c),UINT64_C(0x6ab018c),UINT64_C(0xd53bd068140017c3) },
        { UINT64_C(0x1d0c3e22c),UINT64_C(0x6ab222c),UINT64_C(0xd53bd06897fff6e6) },
        /* run109 call 448: str x19,[TSD+0xa0] off a bare TPIDRRO_EL0 read. */
        { UINT64_C(0x18db69334),UINT64_C(0x6de9334),UINT64_C(0xd53bd068f9000e68) },
        /* run115 call 453: errno TSD read in szone_malloc_should_clear. */
        { UINT64_C(0x1945394d4),UINT64_C(0x69694d4),UINT64_C(0xd53bd06817fffff8) },
        /* run117: Mach reply-port cleanup reads the TSD slot at +16. */
        { UINT64_C(0x1c18563a4),UINT64_C(0x52123a4),UINT64_C(0xd53bd075910083fd) },
        /* run119: libc indexes the guest thread's locale slot. */
        { UINT64_C(0x18dc35dd4),UINT64_C(0x65dd4),UINT64_C(0xd53bd069f944a508) },
        /* run120: alternate unfair-lock entry reads the thread owner slot. */
        { UINT64_C(0x1d0c3c16c),UINT64_C(0x6ab016c),UINT64_C(0xd53bd06952800008) },
        /* run121: a separate libc formatting path reads the locale slot. */
        { UINT64_C(0x18dc35440),UINT64_C(0x65440),UINT64_C(0xf8687928d53bd069) },
        /* run129: unfair-lock fast path re-reads the thread owner slot. */
        { UINT64_C(0x1d0c3c324),UINT64_C(0x6ab0324),UINT64_C(0xd53bd06952800008) },
        /* run122: objc crash-log lock reads the thread owner slot. */
        { UINT64_C(0x1800d5a28),UINT64_C(0x79a28),UINT64_C(0xb9401ac8d53bd076) },
    };
    for (size_t j=0;j<sizeof sites/sizeof sites[0];++j) {
        bool lock_site=j>=3;
        if (lock_site!=after_pthread_register) continue;
        uint64_t pc=sites[j].pc,offset=sites[j].offset,aligned=pc&~UINT64_C(7);
        uint64_t expected=sites[j].expected;
        /* TPIDRRO_EL0 -> TPIDR_EL0, preserving Rt and the adjoining word. */
        uint64_t patched=expected^(UINT64_C(0x20)<<((pc-aligned)*8));
        bool found=false;
        for (size_t i=0;i<guest_cache_text_count;++i) {
            const struct map_record *map=&guest_cache_text[i];
            if (contains(map,aligned,sizeof(long)) && map->permissions[3]=='p' && map->offset+pc-map->low==offset) { found=true;break; }
        }
        if (!found) { errno=EPROTO;return -1; }
        errno=0;
        long word=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
        /* A cache copy that was pre-patched offline already carries the
         * TPIDR_EL0 encoding; accept it instead of failing the run. */
        if (!errno && (uint64_t)word==patched) {
            printf("{\"event\":\"guest_cache_tsd_patch_already_applied\",\"pc\":%" PRIu64 ",\"file_offset\":%" PRIu64 "}\n",pc,offset);
            continue;
        }
        if ((word==-1 && errno) || (uint64_t)word!=expected) { errno=EPROTO;return -1; }
        if (ptrace(PTRACE_POKETEXT,child,(void *)(uintptr_t)aligned,(void *)(uintptr_t)patched)) return -1;
        errno=0;
        word=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
        if ((word==-1 && errno) || (uint64_t)word!=patched) { errno=EPROTO;return -1; }
        printf("{\"event\":\"guest_cache_tsd_patch_verified\",\"pc\":%" PRIu64 ",\"file_offset\":%" PRIu64 ",\"private_mapping\":true}\n",pc,offset);
    }
    return 0;
}

/* Linux leaves TPIDRRO_EL0 zero, so every cache read of it faults. TPIDR_EL0
 * already holds the guest TSD base, so the whole family is rewritten once:
 * scan each private executable cache mapping, match `mrs xN, TPIDRRO_EL0`
 * (0xd53bd060|N) and flip bit 5 to the TPIDR_EL0 encoding. Each write is
 * read back through ptrace and counted. */
static int sweep_guest_cache_tsd(pid_t child) {
    unsigned long sites=0,chunks=0,failed=0,skipped=0;
    for (size_t i=0;i<guest_cache_text_count;++i) {
        const struct map_record *map=&guest_cache_text[i];
        if (map->permissions[3]!='p' || map->permissions[2]!='x') continue;
        for (uint64_t at=map->low;at<map->high;at+=UINT64_C(0x100000)) {
            size_t span=(map->high-at)>UINT64_C(0x100000)?UINT64_C(0x100000):(size_t)(map->high-at);
            static unsigned char block[0x100000];
            struct iovec out={block,span},in={(void *)(uintptr_t)at,span};
            if (syscall(SYS_process_vm_readv,child,&out,1,&in,1,0)!=(ssize_t)span) {
                if (failed<5) printf("{\"event\":\"guest_tsd_sweep_read_failed\",\"low\":%" PRIu64 ",\"span\":%zu}\n",at,span);
                failed++;continue;
            }
            ++chunks;
            for (size_t o=0;o+4<=span;o+=4) {
                uint32_t word;
                memcpy(&word,block+o,4);
                uint64_t pc=at+o,aligned=pc&~UINT64_C(7);
                bool cpu_index=(pc==UINT64_C(0x18db820d8) || pc==UINT64_C(0x18db81ebc)) && (word==UINT32_C(0xd53bd069) || word==UINT32_C(0xd53bd049));
                if (!cpu_index && (word&UINT32_C(0xffffffe0))!=UINT32_C(0xd53bd060)) continue;
                unsigned shift=(unsigned)((pc-aligned)*8);
                errno=0;
                long old=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
                uint32_t half=(uint32_t)(((uint64_t)old)>>shift);
                /* ptrace moves a full 8-byte word here, so an 8-byte-aligned
                 * read-modify-write keeps the neighbouring instruction. */
                if (!cpu_index && !errno && half==(word^UINT32_C(0x20))) { ++sites;continue; }
                if (errno || (half!=word && !(cpu_index && half==UINT32_C(0xd53bd049)))) {
                    /* One cache word is not otherwise visible; leave it for the
                     * reactive table instead of failing the whole sweep. */
                    if (skipped<5) printf("{\"event\":\"guest_tsd_sweep_skipped\",\"pc\":%" PRIu64 ",\"half\":%u,\"peek\":%u,\"errno\":%d}\n",pc,word,half,errno);
                    skipped++;continue;
                }
                /* This consumer extracts a CPU index, not a TSD pointer.
                 * The bounded guest trial exposes CPU index zero here. */
                uint32_t replacement=cpu_index ? UINT32_C(0xaa1f03e9) : word^UINT32_C(0x20);
                uint64_t patched=(uint64_t)old^((uint64_t)(half^replacement)<<shift);
                if (ptrace(PTRACE_POKETEXT,child,(void *)(uintptr_t)aligned,(void *)(uintptr_t)patched)) { failed++;continue; }
                errno=0;
                long back=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
                if (cpu_index && !errno && (uint64_t)back==patched) printf("{\"event\":\"guest_cpu_index_zero_verified\",\"pc\":%" PRIu64 "}\n",pc);
                if (errno || (uint64_t)back!=patched) {
                    if (failed<5) printf("{\"event\":\"guest_tsd_sweep_verify_failed\",\"pc\":%" PRIu64 ",\"errno\":%d}\n",pc,errno);
                    failed++;continue;
                }
                ++sites;
            }
        }
    }
    printf("{\"event\":\"guest_cache_tsd_sweep\",\"chunks\":%lu,\"sites\":%lu,\"failed\":%lu,\"skipped\":%lu}\n",chunks,sites,failed,skipped);
    if (failed || skipped>16) { errno=EPROTO;return -1; }
    return 0;
}

static bool is_guest_cache_text(const struct map_record *map) {
    for (size_t i=0;i<guest_cache_text_count;++i)
        if (same_map(map,&guest_cache_text[i])) return true;
    return false;
}

static int authenticate_callback_code(pid_t child,const struct stat *own) {
    struct map_record maps[512];size_t count;
    if (read_map_records(child,maps,512,&count,NULL)) return -1;
    uintptr_t sites[]={(uintptr_t)native_mprotect_callback,(uintptr_t)native_platform_callback,(uintptr_t)mprotect_completion_brk};
    for (unsigned s=0;s<sizeof(sites)/sizeof(sites[0]);++s) {
        bool found=false;
        for (size_t i=0;i<count;++i) if (contains(&maps[i],sites[s],8) && readable_executable(&maps[i]) && maps[i].permissions[1]=='-' && file_matches(&maps[i],own)) found=true;
        if (!found) { errno=EPROTO;return -1; }
        unsigned char local[8];memcpy(local,(const void *)sites[s],8);
        errno=0;long remote=ptrace(PTRACE_PEEKDATA,child,(void *)sites[s],NULL);
        if ((remote==-1 && errno) || memcmp(local,&remote,8)) { errno=EPROTO;return -1; }
    }
    return 0;
}
/* Parent-side ownership, derived from successful Mach allocation copyouts.
 * No lease is given to a pre-existing anonymous VMA as a whole, since its
 * boundaries can merge with unrelated mappings. This dispatcher currently
 * does not unmap Mach allocations (trap 12 is still a stub). */
static struct guest_vm_lease { uint64_t low,high; } guest_vm_leases[1024];
static size_t guest_vm_lease_count;

static bool guest_private_anonymous(const struct map_record *map) {
    return !map->inode && !map->dev_major && !map->dev_minor && map->permissions[2]=='-' && map->permissions[3]=='p';
}

static int record_guest_vm_allocation(pid_t child,uint64_t copyout,uint64_t requested,int protection,uint64_t alignment) {
    struct map_record maps[512];size_t count;
    uint64_t size=guest_vm_allocation_size(requested);
    errno=0;
    long word=ptrace(PTRACE_PEEKDATA,child,(void *)(uintptr_t)copyout,NULL);
    if (word==-1 && errno) return -1;
    uint64_t low=(uint64_t)word;
    if (!low || !size || size>UINT64_MAX-low || low%alignment ||
        guest_vm_lease_count==sizeof guest_vm_leases/sizeof guest_vm_leases[0]) { errno=EPROTO;return -1; }
    if (read_map_records(child,maps,512,&count,NULL)) return -1;
    for (size_t i=0;i<count;++i) {
        if (!contains(&maps[i],low,size) || !guest_private_anonymous(&maps[i]) ||
            (maps[i].permissions[0]=='r')!=!!(protection&PROT_READ) ||
            (maps[i].permissions[1]=='w')!=!!(protection&PROT_WRITE)) continue;
        guest_vm_leases[guest_vm_lease_count++]=(struct guest_vm_lease){low,low+size};
        printf("{\"event\":\"guest_vm_allocation_verified\",\"call\":%u,\"low\":%" PRIu64 ",\"size\":%" PRIu64 ",\"plausible\":%s}\n",dispatch_completed,low,size,low>=GUEST_VM_FLOOR?"true":"false");
        return 0;
    }
    errno=EPROTO;return -1;
}

static uint64_t guest_vm_lease_end(uint64_t cursor) {
    uint64_t end=cursor;
    for (size_t i=0;i<guest_vm_lease_count;++i)
        if (cursor>=guest_vm_leases[i].low && cursor<guest_vm_leases[i].high && end<guest_vm_leases[i].high)
            end=guest_vm_leases[i].high;
    return end;
}

static int mapped_guest_span(pid_t child,uint64_t address,uint64_t length,int protection,const struct stat *main_file,const struct stat *dyld_file,bool verify,const char *save) {
    struct map_record maps[512];size_t count;
    if (!length || address%(uint64_t)native_page || length%(uint64_t)native_page || length>UINT64_MAX-address || protection<0 || (protection&~7) || ((protection&6)==6)) { errno=EINVAL;return -1; }
    if (read_map_records(child,maps,512,&count,save)) return -1;
    uint64_t cursor=address,end=address+length;
    for (size_t i=0;i<count && cursor<end;++i) {
        if (maps[i].high<=cursor) continue;
        if (maps[i].low>cursor) { errno=EPERM;return -1; }
        if (verify && ((maps[i].permissions[0]=='r')!=!!(protection&1) || (maps[i].permissions[1]=='w')!=!!(protection&2) || (maps[i].permissions[2]=='x')!=!!(protection&4))) { errno=EPROTO;return -1; }
        uint64_t limit=maps[i].high<end ? maps[i].high : end;
        if (file_matches(&maps[i],main_file) || file_matches(&maps[i],dyld_file)) cursor=limit;
        else {
            if ((protection&PROT_EXEC) || !guest_private_anonymous(&maps[i])) { errno=EPERM;return -1; }
            while (cursor<limit) {
                uint64_t next=guest_vm_lease_end(cursor);
                if (next==cursor) { errno=EPERM;return -1; }
                cursor=next<limit?next:limit;
            }
        }
    }
    if (cursor!=end) { errno=ENOMEM;return -1; }
    return 0;
}
static uint32_t darwin_mprotect_errno(uint64_t value) {
    switch (value) {
        case EPERM:return 1;case ENOENT:return 2;case ENOMEM:return 12;case EACCES:return 13;case EINVAL:return 22;
        case ENOTTY:return 25;case ENOTSUP:return 45;case ENOSYS:return 78;case EEXIST:return 17;case ENODEV:return 19;
        default:return 22;
    }
}
static int resume_dispatch(struct state *s,int delivery,int *status) {
    if (expired || dispatch_stops>=TOTAL_STOP_LIMIT) { errno=ETIMEDOUT;return -1; }
    if (ptrace(PTRACE_SYSCALL,s->child,NULL,(void *)(uintptr_t)delivery) || wait_owned(s->child,status)) return -1;
    ++dispatch_stops;
    if (terminal(*status)) { s->terminal_seen=true;s->final_status=*status;errno=ECHILD;return -1; }
    if (!WIFSTOPPED(*status)) { errno=EPROTO;return -1; }
#ifdef EXPERIMENT_THREADS
    if ((unsigned)*status>>16) {
        /* A clone event carries the new thread id in the event message. */
        unsigned long tid=0;
        if (((unsigned)*status>>8)==(SIGTRAP|(PTRACE_EVENT_CLONE<<8)))
            (void)ptrace(PTRACE_GETEVENTMSG,s->child,NULL,&tid);
        if (guest_thread_count<GUEST_THREAD_LIMIT) guest_threads[guest_thread_count++]=tid;
        printf("{\"event\":\"guest_thread_cloned\",\"call\":%u,\"tid\":%lu,\"count\":%zu}\n",dispatch_completed,tid,guest_thread_count);
        return 0;
    }
#endif
    if ((unsigned)*status>>16) { errno=EPROTO;return -1; }
    return 0;
}
/* Darwin thread requests make the calling thread become the workloop
 * servicer, so the committed frame enters the guest workqueue function
 * instead of returning to the caller. Only the tracer can do this. */
static void workq_service_apply(pid_t child,struct user_pt_regs *frame,uint32_t operation) {
    if ((operation&~DISPATCH_ENOSYS_TAG)!=375 || (operation&DISPATCH_ENOSYS_TAG)==0) return;
    uint64_t record[5]={0};
    struct iovec dst={record,sizeof record},src={(void *)workq_mailbox,sizeof record};
    if (syscall(SYS_process_vm_readv,child,&dst,1,&src,1,0)!=sizeof record || record[0]!=WORKQ_MAILBOX_MAGIC) return;
    uint64_t entry=record[1],id=record[2],stack=record[3],object=record[4];
    memset(record,0,sizeof record);
    struct iovec clr={(void *)workq_mailbox,sizeof record},clrsrc={record,sizeof record};
    (void)syscall(SYS_process_vm_writev,child,&clrsrc,1,&clr,1,0);
    workq_pending_entry=entry;workq_pending_id=id;
    printf("{\"event\":\"guest_workq_service_target\",\"entry\":%" PRIu64 ",\"workloop\":%" PRIu64 ",\"stack\":%" PRIu64 ",\"object\":%" PRIu64 "}\n",entry,id,stack,object);
    if (!entry || !stack || !object) return;
    frame->pc=entry;frame->sp=stack&~UINT64_C(15);frame->regs[0]=object;
    printf("{\"event\":\"guest_workq_service_entered\",\"entry\":%" PRIu64 ",\"sp\":%" PRIu64 ",\"object\":%" PRIu64 "}\n",entry,(uint64_t)frame->sp,object);
}
static bool workq_entry_restore(pid_t child,uint64_t entry,uint32_t saved) {
    uint64_t aligned=entry&~UINT64_C(7);unsigned shift=(unsigned)((entry-aligned)*8);
    errno=0;
    long old=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
    if (errno) return false;
    uint64_t patched=(uint64_t)old^((uint64_t)((uint32_t)(((uint64_t)old)>>shift)^saved)<<shift);
    if (ptrace(PTRACE_POKETEXT,child,(void *)(uintptr_t)aligned,(void *)(uintptr_t)patched)) return false;
    errno=0;
    long back=ptrace(PTRACE_PEEKTEXT,child,(void *)(uintptr_t)aligned,NULL);
    return !errno && (uint64_t)back==patched;
}
static int dispatch_mprotect(struct state *s,const struct stat *main_file,const struct stat *dyld_file,const struct stat *own_file) {
    enum dispatch_stage stage=D_ENTRY;
    struct user_pt_regs entry={0};struct darwin_raw_frame saved={0};
    struct user_fpsimd_state saved_fp={0};uint64_t saved_tls[2]={0};size_t saved_tls_length=0;
    uint64_t address=0,length=0,protection=0,argument4=0,argument5=0,argument6=0,argument7=0;
    uint64_t mprotect_pages=0;int mprotect_prot=0;
    bool mach_call=false;uint32_t operation=0,operation_raw=0;
    /* XNU osfmk/arm64/machine_routines.c: platform_syscall() keys on x3:
     * 2 -> thread_set_cthread_self(x0), 3 -> x0 = thread_get_cthread_self(),
     * anything else -> no register change. The kernel leaves x0 alone for 2. */
    bool plat_call=false;uint32_t plat_code=0;uint64_t plat_x0=0;
    bool fault_forwarded=false;
    /* Register sweep: identify the zero base register behaviourally. Each try
     * changes exactly one register that was 0 at the fault and re-runs the same
     * instruction; if the fault moves, that register was the base. No guest
     * instruction is read. */
    enum { SW_NONE, SW_EVAL } sweep_stage=SW_NONE;
    struct user_pt_regs fault_frame={0};
    uint64_t fault_pc=0;uintptr_t fault_si_addr=0;uint32_t sweep_tried=0;
    int sweep_index=-1,sweep_found=-1;bool sweep_captured=false;
    bool tls_tried=false;
    bool host_pending=false;uint64_t host_pc=0,host_sp=0;int host_number=0;
    bool host_signal_active=false;
    uint64_t signaled_pc=0,signaled_sp=0,signaled_x8=0;
    int status=s->stop.wait_status;dispatch_stops=baseline_stops+1;
    if (authenticate_callback_code(s->child,own_file)) { dispatch_reason="callback_code_authentication";return -1; }
    for (;;) {
        struct user_pt_regs r;int number;
        if (read_native_frame(s->child,&r) || dispatch_regset(s->child,PTRACE_GETREGSET,NT_ARM_SYSTEM_CALL,&number,sizeof(number))) { dispatch_reason="dispatch_register_read";return -1; }
        int sig=WSTOPSIG(status),delivery=0;
        dispatch_frame("stop_raw",&r);
        printf("{\"event\":\"dispatch_stop\",\"stage\":%u,\"call\":%u,\"stop\":%u,\"signal\":%d,\"arm_system_call\":%d}\n",stage,dispatch_completed,dispatch_stops,sig,number);
        if (sweep_stage==SW_EVAL) {
            siginfo_t si2={0};
            bool same=false;
            if (sig==SIGSEGV && !ptrace(PTRACE_GETSIGINFO,s->child,NULL,&si2))
                same = ((uintptr_t)si2.si_addr==fault_si_addr && (uint64_t)r.pc==fault_pc);
            printf("{\"event\":\"fault_sweep_eval\",\"call\":%u,\"reg\":%d,\"same_fault\":%s,\"signal\":%d,\"pc\":%" PRIu64 "}\n",dispatch_completed,sweep_index,boolean(same),sig,(uint64_t)r.pc);
            if (!same) {
                sweep_found=sweep_index;
                printf("{\"event\":\"fault_sweep_hit\",\"call\":%u,\"reg\":%d,\"fault_pc\":%" PRIu64 ",\"fault_addr\":%" PRIuPTR ",\"next_pc\":%" PRIu64 ",\"next_signal\":%d}\n",dispatch_completed,sweep_index,fault_pc,fault_si_addr,(uint64_t)r.pc,sig);
            }
            sweep_stage=SW_NONE;
        }
        if (sig==(SIGTRAP|0x80)) {
            struct __ptrace_syscall_info info={0};
            long bytes=ptrace(PTRACE_GET_SYSCALL_INFO,s->child,(void *)sizeof(info),&info);
            if (bytes<(long)offsetof(struct __ptrace_syscall_info,entry) || info.arch!=AUDIT_ARCH_AARCH64 || info.instruction_pointer!=r.pc || info.stack_pointer!=r.sp) { dispatch_reason="syscall_info_authentication";return -1; }
            printf("{\"event\":\"dispatch_syscall_info\",\"call\":%u,\"op\":%u,\"entry_fields_valid\":%s,\"nr\":%" PRIu64 ",\"args\":[",dispatch_completed,info.op,boolean(info.op==PTRACE_SYSCALL_INFO_ENTRY),(uint64_t)info.entry.nr);
            for (unsigned i=0;i<6;++i) printf("%s%" PRIu64,i?",":"",(uint64_t)info.entry.args[i]);
            printf("]}\n");
            if (stage==D_ENTRY) {
                if (info.op!=PTRACE_SYSCALL_INFO_ENTRY || bytes<(long)(offsetof(struct __ptrace_syscall_info,entry)+sizeof(info.entry)) || info.entry.nr!=(uint64_t)(int64_t)number || r.regs[7]!=0) { dispatch_reason="guest_entry_authentication";return -1; }
                entry=r;entry.regs[0]=info.entry.args[0];dispatch_site_pc=(uint64_t)entry.pc;
                for (unsigned i=1;i<6;++i) if (entry.regs[i]!=info.entry.args[i]) { dispatch_reason="public_arguments_mismatch";return -1; }
                dispatch_frame("public_entry",&entry);
                if (dispatch_completed>=418 && dispatch_completed<=448) {
                    uint64_t q1=0,q2=0,w1=0,w2=0;
                    errno=0;long qw=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)0x1daddfa18,NULL);if(!errno)q1=(uint64_t)qw;
                    errno=0;qw=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)0x1daddf9f8,NULL);if(!errno)q2=(uint64_t)qw;
                    if(q1){errno=0;qw=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)q1,NULL);if(!errno)w1=(uint64_t)qw;}
                    if(q2){errno=0;qw=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)q2,NULL);if(!errno)w2=(uint64_t)qw;}
                    printf("{\"event\":\"guest_page_globals_probe\",\"call\":%u,\"pc\":%" PRIu64 ",\"x16\":%" PRIu64 ",\"p2584\":%" PRIu64 ",\"v2584\":%" PRIu64 ",\"p2552\":%" PRIu64 ",\"v2552\":%" PRIu64 "}\n",dispatch_completed,(uint64_t)entry.pc,(uint64_t)entry.regs[16],q1,w1,q2,w2);
                }
                struct darwin_raw_frame partial={0};memcpy(partial.x,entry.regs,sizeof(partial.x));partial.sp=entry.sp;partial.pc=entry.pc;partial.pstate=entry.pstate;
                struct darwin_call call;memset(&call,0,sizeof call);
                /* Mach trap numbers may arrive as 32-bit -N (mov w16,#-N), so the
                 * decode copy is sign-extended from the low 32 bits; the tracee
                 * registers themselves are never modified here. */
                partial.x[16]=(uint64_t)(int64_t)(int32_t)(uint32_t)partial.x[16];
                mach_call=(int64_t)partial.x[16]<0;
                /* The platform selector is not a Mach trap number, so it is
                 * recognised before darwin_decode_call() rather than through it. */
                /* dyld issues x16=0x80000000 as a plain positive value, so the
                 * low 32 bits identify it; Mach trap numbers are sign-extended
                 * small negatives and cannot collide with this. */
                plat_call=(uint32_t)partial.x[16]==0x80000000u;
                bool accepted=plat_call;
                if (plat_call) {
                    plat_code=(uint32_t)partial.x[3];
                    plat_x0=partial.x[0];
                    operation=(uint32_t)0x80000000u;
                    address=plat_x0;length=partial.x[1];protection=partial.x[2];
                } else if ((uint32_t)partial.x[16]==0) {
                    /* Darwin indirect syscall(): number in x0. 259 is nosys in the
                     * public table, so the kernel answer is ENOSYS. */
                    accepted=true;
                    operation=DISPATCH_ENOSYS_TAG|(uint32_t)partial.x[0];operation_raw=0;
                    address=partial.x[1];length=partial.x[2];protection=partial.x[3];
                } else if (darwin_decode_call(&partial,mach_call?DARWIN_DOMAIN_MACH:DARWIN_DOMAIN_BSD,&call)==DARWIN_DECODE_OK &&
                           (mach_call ? ((call.domain==DARWIN_DOMAIN_MACH && (call.number==10 || call.number==12 || call.number==14 || call.number==15 || call.number==18 || call.number==19 || call.number==24 || call.number==26 || call.number==27 || call.number==28 || call.number==29 || call.number==89 || (EXPERIMENT_REPLY_PORT && call.number==47 && !call.arguments[7]))) || (call.domain==DARWIN_DOMAIN_CLOCK_SPECIAL && call.number==3))
                                      : (!call.indirect && call.number<1024))) {
                    accepted=true;
                    bool implemented=mach_call || call.number==74 || call.number==372 || call.number==500 || call.number==294 || call.number==20 || call.number==5 || call.number==3 || call.number==6 || call.number==197 || call.number==202 || call.number==189 || call.number==339 || call.number==153 || call.number==4 || call.number==463 || call.number==338 || call.number==470 || call.number==92 || call.number==48 || call.number==536 || call.number==550 || call.number==366;
                    operation=implemented?call.number:(DISPATCH_ENOSYS_TAG|call.number);operation_raw=call.number;
                    if ((call.number==374 || call.number==375) && (partial.x[6] || partial.x[7])) operation=DISPATCH_ENOSYS_TAG|UINT32_C(0x10000)|call.number;
                    if (((call.number==374 && (uint32_t)partial.x[0]==UINT32_MAX) || call.number==375) && partial.x[2]==1) {
                        uint64_t words[9];
                        struct iovec dst={words,sizeof words},src={(void *)(uintptr_t)partial.x[1],sizeof words};
                        if (syscall(SYS_process_vm_readv,s->child,&dst,1,&src,1,0)==sizeof words)
                            printf("{\"event\":\"guest_workq_kevent_change\",\"ident\":%" PRIu64 ",\"filter\":%d,\"event_flags\":%u,\"fflags\":%u,\"flags\":%" PRIu64 "}\n",words[0],(int)(int16_t)words[1],(unsigned)(uint16_t)(words[1]>>16),(unsigned)(uint32_t)words[3],(uint64_t)partial.x[7]);
                    }
                    if (call.domain==DARWIN_DOMAIN_CLOCK_SPECIAL) operation=DISPATCH_MACH_ABSTIME;
                    address=call.arguments[0];length=call.arguments[1];protection=call.arguments[2];argument4=call.arguments[3];argument5=call.arguments[4];argument6=call.arguments[5];argument7=call.arguments[6];
                }
                if (!accepted || dispatch_completed>=DISPATCH_LIMIT) { dispatch_reason=dispatch_completed>=DISPATCH_LIMIT ? "dispatch_budget_next_event_retained" : "unknown_guest_syscall_retained";dispatch_ok=true;return 0; }
                struct map_record maps[512];size_t count;bool guest_pc=false;
                if (read_map_records(s->child,maps,512,&count,NULL)) return -1;
                for (size_t i=0;i<count;++i) {
                    if (!contains(&maps[i],r.pc,1) || !readable_executable(&maps[i])) continue;
                    guest_pc=file_matches(&maps[i],main_file)||file_matches(&maps[i],dyld_file)||is_guest_cache_text(&maps[i]);
                    if (!guest_pc && !authenticate_host_pc(s->child,r.pc)) { dispatch_reason="guest_site_is_host";return -1; }
                    break;
                }
                if (!mach_call && operation==74) {
                    /* XNU mprotect(): the address must be page aligned, the range
                     * end is rounded up to a page, and WRITE or EXECUTE implies
                     * READ before mach_vm_protect(). A zero length is a no-op
                     * success, which this dispatching path does not model yet. */
                    uint64_t asked=length;
                    if (!length) { dispatch_reason="mprotect_zero_length_retained";dispatch_ok=true;return 0; }
                    if ((address%native_page) || length>UINT64_MAX-address || length>UINT64_MAX-(native_page-1)) {
                        printf("{\"event\":\"guest_mprotect_context\",\"call\":%u,\"lr\":%" PRIu64 ",\"sp\":%" PRIu64 ",\"x19\":%" PRIu64 ",\"x20\":%" PRIu64 ",\"x21\":%" PRIu64 ",\"x22\":%" PRIu64 ",\"x23\":%" PRIu64 ",\"x24\":%" PRIu64 ",\"x25\":%" PRIu64 ",\"x26\":%" PRIu64 ",\"x27\":%" PRIu64 ",\"x28\":%" PRIu64 "}\n",
                            dispatch_completed,(uint64_t)r.regs[30],(uint64_t)r.sp,(uint64_t)r.regs[19],(uint64_t)r.regs[20],(uint64_t)r.regs[21],(uint64_t)r.regs[22],(uint64_t)r.regs[23],(uint64_t)r.regs[24],(uint64_t)r.regs[25],(uint64_t)r.regs[26],(uint64_t)r.regs[27],(uint64_t)r.regs[28]);
                        uint64_t g1=0,g2=0,v1=0,v2=0;
                        errno=0;long w=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)0x1daddfa18,NULL);if(!errno)g1=(uint64_t)w;
                        errno=0;w=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)0x1daddf9f8,NULL);if(!errno)g2=(uint64_t)w;
                        if(g1){errno=0;w=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)g1,NULL);if(!errno)v1=(uint64_t)w;}
                        if(g2){errno=0;w=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)g2,NULL);if(!errno)v2=(uint64_t)w;}
                        printf("{\"event\":\"guest_page_globals\",\"call\":%u,\"p2584\":%" PRIu64 ",\"page_a\":%" PRIu64 ",\"p2552\":%" PRIu64 ",\"page_b\":%" PRIu64 "}\n",dispatch_completed,g1,v1,g2,v2);
                        dispatch_reason="mprotect_unaligned_or_overflow_retained";dispatch_ok=true;return 0;
                    }
                    mprotect_pages=(length+(uint64_t)native_page-1)&~(uint64_t)(native_page-1);
                    mprotect_prot=(int)(protection|((protection&6)?1:0));
                    if (asked!=mprotect_pages) {
                        char line[192];int n=snprintf(line,sizeof line,"{\"event\":\"guest_mprotect_normalized\",\"call\":%u,\"asked\":%" PRIu64 ",\"pages\":%" PRIu64 "}\n",dispatch_completed,asked,mprotect_pages);
                        if (n>0 && (size_t)n<sizeof line) { ssize_t ig=write(1,line,(size_t)n); (void)ig; }
                    }
                }
                if (!guest_pc || (!mach_call && operation==74 && (mprotect_prot>7 || mapped_guest_span(s->child,address,mprotect_pages,mprotect_prot,main_file,dyld_file,false,NULL)))) { dispatch_reason="mprotect_subset_rejected_retained";dispatch_ok=true;return 0; }
                if (mach_call && operation==24 && length && !(length&3)) {
                    uint64_t aligned=length&~UINT64_C(7);
                    errno=0;
                    long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)aligned,NULL);
                    if (!(word==-1 && errno)) {
                        uint32_t options=(uint64_t)word>>((length-aligned)*8);
                        if (!guest_port_construct_flags_supported(options)) {
                            printf("{\"event\":\"guest_port_construct_retained\",\"call\":%u,\"options\":%u}\n",dispatch_completed,options);
                            dispatch_reason="guest_port_options_unsupported_retained";dispatch_ok=true;return 0;
                        }
                    }
                }
                if (!mach_call && operation==366) {
                    bool start_ok=false,workq_ok=false;
                    for (size_t i=0;i<count;++i) {
                        if (!readable_executable(&maps[i]) || (!is_guest_cache_text(&maps[i]) && !file_matches(&maps[i],main_file))) continue;
                        start_ok|=contains(&maps[i],address,4);workq_ok|=contains(&maps[i],length,4);
                    }
                    if (!start_ok || !workq_ok || (address&3) || (length&3)) { dispatch_reason="pthread_entry_provenance_rejected";dispatch_ok=true;return 0; }
                }
                int skip=-1,actual;
                if (dispatch_regset(s->child,PTRACE_SETREGSET,NT_ARM_SYSTEM_CALL,&skip,sizeof(skip)) || dispatch_regset(s->child,PTRACE_GETREGSET,NT_ARM_SYSTEM_CALL,&actual,sizeof(actual)) || actual!=-1) { dispatch_reason="cancel_readback_failed";return -1; }
                printf("{\"event\":\"%s_cancelled\",\"operation\":%u,\"call\":%u,\"address\":%" PRIu64 ",\"length\":%" PRIu64 ",\"protection\":%" PRIu64 ",\"metadata_readback\":%d}\n",(plat_call?"platform":mach_call?"mach_self":operation==372?"thread_selfid":operation==500?"getentropy":operation==294?"shared_region":operation==366?"bsdthread_register":"mprotect"),operation,dispatch_completed,address,length,protection,actual);
                stage=D_SKIP_EXIT;
            } else if (stage==D_SKIP_EXIT) {
                if (info.op!=PTRACE_SYSCALL_INFO_EXIT || bytes<(long)(offsetof(struct __ptrace_syscall_info,exit.is_error)+sizeof(info.exit.is_error)) || number!=-1 || r.pc!=entry.pc || r.sp!=entry.sp || r.regs[7]!=1 || r.regs[8]!=entry.regs[8] || r.regs[16]!=entry.regs[16] || info.exit.rval!=(int64_t)r.regs[0]) { dispatch_reason="cancelled_exit_mismatch";return -1; }
                stage=D_SKIP_SIGNAL;
            } else if (stage==D_CALLBACK) {
                if (authenticate_host_pc(s->child,r.pc)) { dispatch_reason="callback_host_source_mismatch";return -1; }
                if (info.op==PTRACE_SYSCALL_INFO_ENTRY && !host_pending && number>=0 && number<512 && info.entry.nr==(uint64_t)number && r.regs[8]==(uint64_t)number) { host_pending=true;host_pc=r.pc;host_sp=r.sp;host_number=number; }
                else if (info.op==PTRACE_SYSCALL_INFO_EXIT && host_pending && r.pc==host_pc && r.sp==host_sp && number==host_number) host_pending=false;
                else if (info.op==PTRACE_SYSCALL_INFO_EXIT && host_pending && host_number==SYS_rt_sigreturn && host_signal_active && number==-1 && r.pc==signaled_pc && r.sp==signaled_sp && r.regs[8]==signaled_x8) {
                    /* A normal Linux rt_sigreturn restores the interrupted PC/SP.
                     * Match the exact host signal context we delivered; no frame,
                     * signal metadata or syscall metadata is changed here. */
                    printf("{\"event\":\"callback_signal_return_authenticated\",\"call\":%u,\"pc\":%" PRIu64 ",\"sp\":%" PRIu64 ",\"raw_x8\":%" PRIu64 "}\n",dispatch_completed,signaled_pc,signaled_sp,signaled_x8);
                    host_pending=false;host_signal_active=false;
                }
                else { dispatch_reason="callback_host_syscall_pair_mismatch";return -1; }
            } else { dispatch_reason="unexpected_syscall_while_signal_pending";return -1; }
        } else {
            siginfo_t si={0};
            if (ptrace(PTRACE_GETSIGINFO,s->child,NULL,&si)) { dispatch_reason="dispatch_siginfo_failed";return -1; }
            if (sig==SIGSEGV && dispatch_fault_fd>=0 && !fault_forwarded && sweep_found<0) {
                if (!tls_tried) {
                    /* Last host-side avenue: TPIDR_EL0 (first NT_ARM_TLS word) is the
                     * only thread pointer a tracer can write. Set it to the base the
                     * guest stored and re-run the same instruction unchanged. */
                    uint64_t tls[2]={0,0};size_t len=0;uint64_t back[2]={0,0};size_t blen=0;
                    tls_tried=true;
                    int get_rc=dispatch_tls(s->child,tls,&len);
                    uint64_t want=dispatch_cthread_self;
                    int set_rc=-2,reget_rc=-2;
                    if (get_rc==0 && want) {
                        uint64_t w[2]={want,0};
                        set_rc=dispatch_regset(s->child,PTRACE_SETREGSET,NT_ARM_TLS,w,sizeof w)?-errno:0;
                        reget_rc=dispatch_tls(s->child,back,&blen);
                    }
                    printf("{\"event\":\"fault_tls_attempt\",\"call\":%u,\"get_rc\":%d,\"len\":%zu,\"want\":%" PRIu64 ",\"set_rc\":%d,\"reget_rc\":%d,\"tls0_before\":%" PRIu64 ",\"tls0_after\":%" PRIu64 "}\n",dispatch_completed,get_rc,len,want,set_rc,reget_rc,tls[0],back[0]);
                }
                if (!sweep_captured) {
                    fault_frame=r;fault_pc=(uint64_t)r.pc;fault_si_addr=(uintptr_t)si.si_addr;sweep_captured=true;
                    unsigned zeros=0;
                    for (int j=0;j<31;++j) if (!fault_frame.regs[j]) ++zeros;
                    printf("{\"event\":\"fault_sweep_begin\",\"call\":%u,\"pc\":%" PRIu64 ",\"si_addr\":%" PRIuPTR ",\"zero_registers\":%u}\n",dispatch_completed,fault_pc,fault_si_addr,zeros);
                }
                int pick=-1;
                for (int j=0;j<31;++j) if (!(sweep_tried&(1u<<j)) && !fault_frame.regs[j]) { pick=j;break; }
                if (pick>=0) {
                    sweep_tried|=1u<<pick;sweep_index=pick;sweep_stage=SW_EVAL;
                    /* Prefer the base the guest itself stored through the platform
                     * selector; fall back to the readable stack page. */
                    uint64_t sweep_value=dispatch_cthread_self?dispatch_cthread_self:fault_frame.sp;
                    struct user_pt_regs probe=fault_frame;probe.regs[pick]=sweep_value;
                    if (write_native_frame(s->child,&probe)) { dispatch_reason="fault_sweep_writeback";return -1; }
                    printf("{\"event\":\"fault_sweep_try\",\"call\":%u,\"reg\":%d,\"value\":%" PRIu64 ",\"source\":\"%s\"}\n",dispatch_completed,pick,sweep_value,dispatch_cthread_self?"platform_base":"stack");
                    if (resume_dispatch(s,0,&status)) { dispatch_reason=expired?"watchdog":"fault_sweep_resume";return -1; }
                    continue;
                }
                printf("{\"event\":\"fault_sweep_exhausted\",\"call\":%u,\"tried\":%u,\"result\":\"%s\"}\n",dispatch_completed,(unsigned)__builtin_popcount(sweep_tried),"no_zero_register_is_base");
            }
            if (sig==SIGSEGV && dispatch_fault_fd>=0 && !fault_forwarded) {
                /* Scan the guest stack page outward from SP for 64-bit words that
                 * fall inside the shared cache's executable range, so the retained
                 * fault's caller chain can be named against cache symbols after the
                 * run. Reads guest stack words only; the guest is not modified and
                 * no frame-pointer chain is assumed. */
                {
                    uint64_t sp_now=(uint64_t)r.sp;
                    uint64_t base=sp_now&~(uint64_t)0xfff,top=base+0x2000,hits[48];
                    unsigned nhits=0;
                    for (uint64_t at=base;at<top && nhits<48;at+=8) {
                        errno=0;long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)at,NULL);
                        if (errno) { if (at>sp_now) break; else continue; }
                        uint64_t value=(uint64_t)word;
                        if (value>=0x180000000ULL && value<0x1f0000000ULL && !(value&3)) hits[nhits++]=value;
                    }
                    printf("{\"event\":\"guest_fault_backtrace\",\"call\":%u,\"source\":\"stack_scan\",\"hits\":%u,\"pcs\":[",dispatch_completed,nhits);
                    for (unsigned j=0;j<nhits;++j) printf("%s%" PRIu64,j?",":"",hits[j]);
                    printf("]}\n");
                }
                /* Deliver the guest's own fault to the owned handler in the same
                 * process, which records the kernel's ESR. No guest instruction
                 * is read or changed; the handler exits with 128+SIGSEGV. */
                struct baseline_fault report;memset(&report,0,sizeof report);
                uint64_t site=(uint64_t)r.pc;
                 errno=0;
                 long pair=ptrace(PTRACE_PEEKTEXT,s->child,(void *)(uintptr_t)(site&~UINT64_C(7)),NULL);
                 int peek_error=errno;
                 printf("{\"event\":\"guest_fault_base_probe\",\"instruction\":%u,\"peek_error\":%d,\"regs\":[",(uint32_t)((uint64_t)pair>>((site&7)*8)),peek_error);
                 for (unsigned i=0;i<31;++i) printf("%s%" PRIu64,i?",":"",(uint64_t)r.regs[i]);
                 puts("]}");
                 fault_forwarded=true;
                printf("{\"event\":\"guest_fault_forward\",\"call\":%u,\"pc\":%" PRIu64 ",\"si_addr\":%" PRIuPTR ",\"si_code\":%d}\n",dispatch_completed,(uint64_t)r.pc,(uintptr_t)si.si_addr,si.si_code);
                if (ptrace(PTRACE_CONT,s->child,NULL,(void *)(uintptr_t)SIGSEGV)) { dispatch_reason="fault_forward_failed";return -1; }
                if (dispatch_read_fault(&report) || report.magic!=BASELINE_FAULT_MAGIC) { dispatch_reason="fault_report_missing";return -1; }
                printf("{\"event\":\"guest_fault_classified\",\"call\":%u,\"pc\":%" PRIu64 ",\"sp\":%" PRIu64 ",\"si_addr\":%" PRIu64 ",\"si_code\":%d,\"esr_present\":%d,\"esr\":\"0x%" PRIx64 "\",\"ec\":%u,\"wnr\":%u,\"access\":\"%s\",\"cs_bit\":%u}\n",
                    dispatch_completed,(uint64_t)report.pc,(uint64_t)report.sp,report.address,report.code,report.present,report.esr,report.ec,report.wnr,
                    report.present ? (report.wnr ? "write" : "read") : "unknown", (unsigned)((report.esr>>8)&1u));
                dispatch_reason="guest_fault_classified_retained";dispatch_ok=true;return 0;
            }
            if (workq_entry_armed && (uint64_t)r.pc==workq_pending_entry) {
                /* One-shot entry breakpoint: restore the original instruction
                 * and resume so the worker runs its real first instruction. */
                bool restored=workq_entry_restore(s->child,workq_pending_entry,(uint32_t)workq_saved_word);
                workq_entry_armed=false;workq_entry_running=true;
                printf("{\"event\":\"guest_workq_entry_hit\",\"call\":%u,\"entry\":%" PRIu64 ",\"restored\":%s}\n",dispatch_completed,workq_pending_entry,boolean(restored));
                /* Consume the one-shot breakpoint stop: rewind nothing, just
                 * resume the guest so it executes the restored instruction. */
                if (restored && !ptrace(PTRACE_SYSCALL,s->child,NULL,NULL)) {
                    int next_status=0;
                    if (!wait_owned(s->child,&next_status) && WIFSTOPPED(next_status)) {
                        printf("{\"event\":\"guest_workq_entry_resumed\",\"pc\":%" PRIu64 "}\n",(uint64_t)r.pc);
                    }
                }
            }
            printf("{\"event\":\"dispatch_signal\",\"call\":%u,\"stage\":%u,\"signal\":%d,\"si_signo\":%d,\"si_code\":%d,\"si_syscall\":%d,\"si_arch\":%u,\"call_addr\":%" PRIuPTR "}\n",dispatch_completed,stage,sig,si.si_signo,si.si_code,si.si_syscall,si.si_arch,(uintptr_t)si.si_call_addr);
            if (sig==SIGTRAP) {
                if (stage==0 && si.si_code==TRAP_BRKPT) {
                    uint64_t ptr=(uint64_t)r.regs[5],len=(uint64_t)r.regs[6];
                    char text[512]={0};
                    if (len>0 && len<=sizeof text-1 && ptr) {
                        struct iovec iv={text,len},rem={(void *)(uintptr_t)ptr,len};
                        if (syscall(SYS_process_vm_readv,s->child,&iv,1,&rem,1,0)==(ssize_t)len) {
                            bool printable=true;
                            for (uint64_t i=0;i<len && printable;++i) {
                                unsigned char c=(unsigned char)text[i];
                                if (!c) break;
                                if (c<0x20 || c>0x7e) printable=false;
                            }
                            if (printable) printf("{\"event\":\"guest_brk_message\",\"pc\":%" PRIu64 ",\"text\":\"%s\"}\n",(uint64_t)r.pc,text);
                        }
                    }
                }

                if (stage==0 && ((uint64_t)r.pc==UINT64_C(0x18db914b4) || (uint64_t)r.pc==UINT64_C(0x18db926ec))) {
                    uint64_t annotation[8]={0};char text[128]={0};
                    struct iovec ar={annotation,sizeof annotation},ag={(void *)(uintptr_t)UINT64_C(0x1dd13d840),sizeof annotation};
                    if (syscall(SYS_process_vm_readv,s->child,&ar,1,&ag,1,0)==sizeof annotation && annotation[1]) {
                        ar=(struct iovec){text,sizeof text-1};ag=(struct iovec){(void *)(uintptr_t)annotation[1],sizeof text-1};
                        if (syscall(SYS_process_vm_readv,s->child,&ar,1,&ag,1,0)>0)
                            printf("{\"event\":\"guest_dispatch_annotation\",\"code\":%" PRIu64 ",\"text\":\"%s\"}\n",annotation[7],text);
                    }
                }
                if (stage==0 && ((uint64_t)r.pc==UINT64_C(0x1d0ce0fec) || (uint64_t)r.pc==UINT64_C(0x1d0ce0f84))) {
                    uint32_t features=0;
                    struct iovec fr={&features,sizeof features},fg={(void *)(uintptr_t)UINT64_C(0x1e1ea5738),sizeof features};
                    ssize_t got=syscall(SYS_process_vm_readv,s->child,&fr,1,&fg,1,0);
                    printf("{\"event\":\"guest_pthread_features_at_stop\",\"bytes\":%zd,\"features\":%u}\n",got,features);
                    uint64_t reason=0;
                    struct iovec rr={&reason,sizeof reason},rg={(void *)(uintptr_t)UINT64_C(0x1defb6518),sizeof reason};
                    ssize_t reason_bytes=syscall(SYS_process_vm_readv,s->child,&rr,1,&rg,1,0);
                    printf("{\"event\":\"guest_pthread_annotation_code\",\"bytes\":%zd,\"code\":%" PRIu64 "}\n",reason_bytes,reason);
                    uint64_t message=0;char text[96]={0};
                    struct iovec a={&message,sizeof message},b={(void *)(uintptr_t)UINT64_C(0x1defb64e8),sizeof message};
                    if (syscall(SYS_process_vm_readv,s->child,&a,1,&b,1,0)==sizeof message && message) {
                        a=(struct iovec){text,sizeof text-1};b=(struct iovec){(void *)(uintptr_t)message,sizeof text-1};
                        if (syscall(SYS_process_vm_readv,s->child,&a,1,&b,1,0)>0)
                            printf("{\"event\":\"guest_pthread_annotation\",\"text\":\"%s\"}\n",text);
                    }
                }

                printf("{\"event\":\"guest_trap_detail\",\"call\":%u,\"si_addr\":%" PRIuPTR ",\"x5\":%" PRIu64 ",\"x8\":%" PRIu64 ",\"x16\":%" PRIu64 ",\"lr\":%" PRIu64 ",\"fp\":%" PRIu64 ",\"words\":[",dispatch_completed,(uintptr_t)si.si_addr,(uint64_t)r.regs[5],(uint64_t)r.regs[8],(uint64_t)r.regs[16],(uint64_t)r.regs[30],(uint64_t)r.regs[29]);
                for (int k=-3;k<=1;++k) {
                    uint64_t at=(uint64_t)r.pc+(uint64_t)(int64_t)(k*4);
                    errno=0;long w=ptrace(PTRACE_PEEKTEXT,s->child,(void *)(uintptr_t)(at&~(uint64_t)7),NULL);
                    uint32_t half=(uint32_t)((uint64_t)w>>((at&7)*8));
                    printf("%s%u",k>-3?",":"",half);
                }
                printf("]}\n");
                /* Name the caller chain of an unclassified SIGTRAP from stack words. */
                uint64_t sp_now=(uint64_t)r.sp,base=sp_now&~(uint64_t)0xfff,top=base+0x2000,hits[40];
                unsigned nhits=0;
                for (uint64_t at=base;at<top && nhits<40;at+=8) {
                    errno=0;long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)at,NULL);
                    if (errno) { if (at>sp_now) break; else continue; }
                    uint64_t value=(uint64_t)word;
                    if (((value>=0x180000000ULL && value<0x1f0000000ULL) || (value>=0x240000000ULL && value<0x240090000ULL)) && !(value&3)) hits[nhits++]=value;
                }
                printf("{\"event\":\"guest_trap_backtrace\",\"call\":%u,\"sp\":%" PRIu64 ",\"pc\":%" PRIu64 ",\"hits\":%u,\"pcs\":[",dispatch_completed,sp_now,(uint64_t)r.pc,nhits);
                for (unsigned i=0;i<nhits;++i) printf("%s%" PRIu64,i?",":"",hits[i]);
                printf("]}\n");
                uint64_t fp=(uint64_t)r.regs[29],prev=0;
                printf("{\"event\":\"guest_trap_fpchain\",\"call\":%u,\"fp\":%" PRIu64 ",\"lrs\":[",dispatch_completed,fp);
                unsigned n=0;
                while (n<24 && fp && !(fp&7) && fp>sp_now && fp-sp_now<0x400000) {
                    errno=0;long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)(fp+8),NULL);
                    if (errno) break;
                    printf("%s%" PRIu64,n?",":"",(uint64_t)word);
                    prev=fp;
                    errno=0;word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)fp,NULL);
                    if (errno) break;
                    uint64_t next=(uint64_t)word;
                    if (next<=prev) break;
                    fp=next;++n;
                }
                printf("]}\n");
            }
            /* darwin _abort_with_payload hands the payload (ptr,len) in x5/x6;
             * capture it verbatim so an abort reason is never guessed. */
            if ((uint64_t)r.pc==UINT64_C(0x1c18618b4) || (uint64_t)r.pc==UINT64_C(0x1c1881b54) || (uint64_t)r.pc==UINT64_C(0x24006ebec)) {
                uint64_t ptr=r.regs[5],len=r.regs[6];
                if (len>0 && len<=UINT64_C(0x400)) {
                    unsigned char payload[0x400];
                    struct iovec out={payload,(size_t)len},in={(void *)(uintptr_t)ptr,(size_t)len};
                    ssize_t got=syscall(SYS_process_vm_readv,s->child,&out,1,&in,1,0);
                    if (got==(ssize_t)len) {
                        char text[0x400*2+1];
                        for (size_t i=0;i<len;++i) snprintf(text+2*i,3,"%02x",payload[i]);
                        printf("{\"event\":\"guest_abort_payload\",\"call\":%u,\"pc\":%" PRIu64 ",\"len\":%" PRIu64 ",\"hex\":\"%s\"}\n",dispatch_completed,(uint64_t)r.pc,len,text);
                    } else printf("{\"event\":\"guest_abort_payload_unreadable\",\"call\":%u,\"ptr\":%" PRIu64 ",\"len\":%" PRIu64 ",\"got\":%zd}\n",dispatch_completed,ptr,len,got);
                } else printf("{\"event\":\"guest_abort_payload_unreadable\",\"call\":%u,\"ptr\":%" PRIu64 ",\"len\":%" PRIu64 "}\n",dispatch_completed,ptr,len);
            }
            if (si.si_signo==SIGSEGV && si.si_code>0)
                printf("{\"event\":\"dispatch_fault_address\",\"call\":%u,\"pc\":%" PRIu64 ",\"fault_addr\":%" PRIuPTR "}\n",dispatch_completed,(uint64_t)r.pc,(uintptr_t)si.si_addr);
            if (stage==D_SKIP_SIGNAL) {
                if (sig!=SIGSYS || si.si_signo!=SIGSYS || si.si_code!=1 || si.si_syscall!=-1 || si.si_arch!=AUDIT_ARCH_AARCH64 || number!=-1 || (uintptr_t)si.si_call_addr!=entry.pc || r.pc!=entry.pc || r.sp!=entry.sp || r.regs[8]!=entry.regs[8] || r.regs[16]!=entry.regs[16] || !darwin_ptrace_recover(&entry,&r,&saved)) { dispatch_reason="cancel_signal_not_authenticated";return -1; }
                struct darwin_call call;memset(&call,0,sizeof call);
                struct darwin_raw_frame nrm_saved=saved;nrm_saved.x[16]=(uint64_t)(int64_t)(int32_t)(uint32_t)saved.x[16];
                if (!plat_call && (darwin_decode_call(&nrm_saved,mach_call?DARWIN_DOMAIN_MACH:DARWIN_DOMAIN_BSD,&call)!=DARWIN_DECODE_OK || call.number!=operation_raw || call.arguments[0]!=address || call.arguments[1]!=length || call.arguments[2]!=protection)) { dispatch_reason="recovered_call_mismatch";return -1; }
                if (plat_call && ((uint32_t)saved.x[3]!=plat_code || saved.x[0]!=plat_x0)) { dispatch_reason="recovered_platform_mismatch";return -1; }
                if (dispatch_regset(s->child,PTRACE_GETREGSET,NT_PRFPREG,&saved_fp,sizeof(saved_fp)) ||
                    dispatch_tls(s->child,saved_tls,&saved_tls_length) || saved_tls_length!=original_host_tls_length ||
                    (saved_tls_length==16 && saved_tls[1]!=original_host_tls[1])) { dispatch_reason="original_host_tls_or_fp_mismatch";return -1; }
                if (saved_tls[0]!=original_host_tls[0]) {
                    if (dispatch_switch_tls(s->child,original_host_tls,original_host_tls_length)) { dispatch_reason="host_tls_switch_failed";return -1; }
                    printf("{\"event\":\"callback_guest_tls_switched\",\"call\":%u,\"guest\":%" PRIu64 ",\"host\":%" PRIu64 "}\n",dispatch_completed,saved_tls[0],original_host_tls[0]);
                }
                dispatch_fp("saved",&saved_fp);
                printf("{\"event\":\"callback_tls_before\",\"call\":%u,\"bytes\":%zu,\"words\":[%" PRIu64 ",%" PRIu64 "]}\n",dispatch_completed,saved_tls_length,saved_tls[0],saved_tls[1]);
                struct user_pt_regs native=r;native.sp=callback_stack_top;native.regs[30]=(uintptr_t)mprotect_completion_brk;
                if (plat_call) {
                    /* A skipped host syscall returns -ENOSYS in x0 and would erase
                     * the selector result, so deliver it from an owned callback. */
                    native.pc=(uintptr_t)native_platform_callback;
                    native.regs[0]=plat_code;native.regs[1]=plat_x0;native.regs[2]=0;native.regs[3]=0;
                } else {
                    native.pc=(uintptr_t)native_mprotect_callback;
                    native.regs[0]=operation;native.regs[1]=address;native.regs[2]=!mach_call && operation==74 ? mprotect_pages : length;
                    native.regs[3]=!mach_call && operation==74 ? (uint64_t)mprotect_prot : protection;native.regs[4]=argument4;native.regs[5]=argument5;native.regs[6]=argument6;native.regs[7]=argument7;
                }
                if (write_native_frame(s->child,&native)) { dispatch_reason="callback_frame_writeback";return -1; }
                dispatch_frame("callback_entry_readback",&native);stage=D_CALLBACK;
            } else if (stage==D_CALLBACK && sig==SIGTRAP && si.si_signo==SIGTRAP && si.si_code==TRAP_BRKPT && r.pc==(uintptr_t)mprotect_completion_brk && r.sp==callback_stack_top && !host_pending && !host_signal_active) {
                if (authenticate_callback_code(s->child,own_file)) { dispatch_reason="completion_code_mismatch";return -1; }
                int64_t value=(int64_t)r.regs[0];uint64_t linux_error=r.regs[1];uint32_t darwin_error=mach_call||!linux_error?0:darwin_mprotect_errno(linux_error);
                printf("{\"event\":\"%s_callback_return\",\"operation\":%u,\"call\":%u,\"value\":%" PRId64 ",\"linux_errno\":%" PRIu64 ",\"darwin_errno\":%u,\"same_child\":true,\"owned_brk\":true}\n",(plat_call?"platform":mach_call?"mach_self":operation==372?"thread_selfid":operation==500?"getentropy":operation==294?"shared_region":operation==366?"bsdthread_register":"mprotect"),operation,dispatch_completed,value,linux_error,darwin_error);
                if (plat_call ? linux_error!=0
                              : (mach_call ? (value<0 || (operation!=DISPATCH_MACH_ABSTIME && (uint64_t)value>UINT32_MAX) || linux_error) : (operation==372 || operation==20) ? (value<=0 || linux_error) : operation==5 || operation==463 ? (value==-1 ? !darwin_error : (value<0 || linux_error)) : operation==338 || operation==470 ? (value==-1 ? !darwin_error : (value<0 || linux_error)) : operation==197 ? (value<=0 || linux_error) : operation==366 ? (value<0 || value>INT32_MAX || linux_error) : operation==6 ? (value==-1 ? !darwin_error : (value!=0 || linux_error)) : operation==153 ? (value==-1 ? !darwin_error : (value<0 || linux_error)) : (operation==3 || operation==4) ? (value==-1 ? !darwin_error : (value<0 || linux_error)) : operation==202 ? (value!=0 || linux_error) : ((value!=0 && value!=-1) || (!value && linux_error) || (value==-1 && !darwin_error)))) { { printf("{\"event\":\"unsupported_native_result\",\"call\":%u,\"operation\":%" PRIu64 ",\"value\":%" PRId64 ",\"linux_error\":%" PRIu64 ",\"mach_call\":%s}\n",dispatch_completed,(uint64_t)operation,(int64_t)value,(uint64_t)linux_error,boolean(mach_call)); dispatch_reason="unsupported_native_result_retained";return -1; } }
                char filename[64];snprintf(filename,sizeof(filename),"mprotect-%02u-after.maps",dispatch_completed);
                if (!mach_call && operation==536 && !value) {
                    if (record_guest_cache_text(s->child,argument4,protection)) { dispatch_reason="guest_cache_text_readback_failed";return -1; }
                    if (patch_guest_cache_tsd(s->child,false)) { dispatch_reason="guest_cache_tsd_patch_failed";return -1; }
                }
                if (mach_call && operation==47 && !value && (argument5>>32)==3409) {
                    uint32_t reply[10];
                    struct iovec dst={reply,sizeof reply},src={(void *)(uintptr_t)address,sizeof reply};
                    if (syscall(SYS_process_vm_readv,s->child,&dst,1,&src,1,0)==sizeof reply)
                        printf("{\"event\":\"guest_debug_port_wire\",\"id\":%u,\"size\":%u,\"complex\":%u,\"slot7\":%u,\"slot8\":%u}\n",reply[5],reply[1],reply[0]>>31,reply[7],reply[8]);
                }
                if (!mach_call && operation==366 && !linux_error) {
                    if (patch_guest_cache_tsd(s->child,true)) { dispatch_reason="guest_lock_tsd_patch_failed";return -1; }
                    if (sweep_guest_cache_tsd(s->child)) { dispatch_reason="guest_tsd_sweep_failed";return -1; }
                    struct guest_pthread_registration layout;
                    for (size_t i=0;i<sizeof layout;i+=sizeof(long)) {
                        errno=0;
                        long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)(argument4+i),NULL);
                        if (word==-1 && errno) { dispatch_reason="pthread_copyout_unreadable";return -1; }
                        memcpy((unsigned char *)&layout+i,&word,sizeof word);
                    }
                    if (layout.version!=sizeof layout || layout.main_qos || layout.stack_hint || layout.mutex_policy) {
                        dispatch_reason="pthread_copyout_mismatch";return -1;
                    }
                    printf("{\"event\":\"guest_pthread_registration_verified\",\"call\":%u,\"bytes\":%zu,\"tsd_offset\":%u}\n",dispatch_completed,sizeof layout,layout.tsd_offset);
                    {   /* Which registered pointer is a real code entry? */
                        uint32_t w0=0,w1=0;
                        struct iovec d0={&w0,4},s0={(void *)(uintptr_t)address,4};
                        struct iovec d1={&w1,4},s1={(void *)(uintptr_t)length,4};
                        (void)syscall(SYS_process_vm_readv,s->child,&d0,1,&s0,1,0);
                        (void)syscall(SYS_process_vm_readv,s->child,&d1,1,&s1,1,0);
                        printf("{\"event\":\"guest_pthread_entry_words\",\"thread_start\":%" PRIu64 ",\"thread_word\":%u,\"workq\":%" PRIu64 ",\"workq_word\":%u}\n",address,w0,length,w1);
                    }
                }
                if (mach_call && operation==89 && !value) {
                    errno=0;
                    long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)address,NULL);
                    if ((word==-1 && errno) || (uint64_t)word!=UINT64_C(0x100000001)) { dispatch_reason="guest_timebase_readback_failed";return -1; }
                    printf("{\"event\":\"guest_timebase_verified\",\"call\":%u,\"numer\":1,\"denom\":1}\n",dispatch_completed);
                }
                if (mach_call && operation==24 && !value) {
                    uint64_t aligned=argument4&~UINT64_C(7);
                    unsigned shift=(unsigned)(argument4-aligned)*8;
                    errno=0;
                    long word=ptrace(PTRACE_PEEKDATA,s->child,(void *)(uintptr_t)aligned,NULL);
                    uint32_t name=(uint64_t)word>>shift;
                    if ((word==-1 && errno) || (argument4&3) || !name || name==UINT32_MAX) { dispatch_reason="guest_port_construct_readback_failed";return -1; }
                    printf("{\"event\":\"guest_port_construct_verified\",\"call\":%u,\"name\":%u}\n",dispatch_completed,name);
                }
                if (mach_call && (operation==10 || operation==15) && !value && record_guest_vm_allocation(s->child,length,protection,operation==10?PROT_READ|PROT_WRITE:(int)argument6,operation==10?(uint64_t)native_page:GUEST_PAGE_BYTES)) { dispatch_reason="guest_vm_allocation_readback_failed";return -1; }
                if (!mach_call && operation==74 && !value && mapped_guest_span(s->child,address,mprotect_pages,mprotect_prot,main_file,dyld_file,true,filename)) { dispatch_reason="native_protection_readback_mismatch";return -1; }
                struct user_fpsimd_state restored;uint64_t tls[2];size_t tls_bytes;
                if (dispatch_tls(s->child,tls,&tls_bytes) || tls_bytes!=saved_tls_length || memcmp(tls,original_host_tls,tls_bytes) ||
                     (saved_tls[0]!=original_host_tls[0] && dispatch_switch_tls(s->child,saved_tls,saved_tls_length)) || dispatch_regset(s->child,PTRACE_SETREGSET,NT_PRFPREG,&saved_fp,sizeof(saved_fp)) || dispatch_regset(s->child,PTRACE_GETREGSET,NT_PRFPREG,&restored,sizeof(restored)) || memcmp(restored.vregs,saved_fp.vregs,sizeof(restored.vregs)) || restored.fpcr!=saved_fp.fpcr || restored.fpsr!=saved_fp.fpsr) { dispatch_reason="fp_tls_restore_mismatch";return -1; }
                dispatch_fp("restored_readback",&restored);
                struct darwin_result result;struct user_pt_regs desired;
                if (plat_call) {
                    /* platform_syscall() writes only x0 (case 3); x1..x30, sp, pc
                     * and pstate keep the values observed at the call site. */
                    uint64_t expected=plat_code==3?dispatch_cthread_self:plat_x0;
                    if ((uint64_t)value!=expected) { dispatch_reason="platform_cthread_mismatch";return -1; }
                    struct darwin_raw_frame f=saved;
                    if (plat_code==3) f.x[0]=expected;
                    if (!darwin_ptrace_commit(&f,&desired) || write_native_frame(s->child,&desired)) { dispatch_reason="platform_writeback_failed";return -1; }
                } else if (operation==DISPATCH_MACH_ABSTIME) {
                    struct timespec now;
                    if (clock_gettime(CLOCK_MONOTONIC,&now) ||
                        (uint64_t)value>(uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec) {
                        dispatch_reason="guest_abstime_outside_host_clock";return -1;
                    }
                    /* ARM64 fast trap updates x0 only, unlike kern_return_t. */
                    struct darwin_raw_frame f=saved;
                    f.x[0]=(uint64_t)value;
                    if (!darwin_ptrace_commit(&f,&desired) || write_native_frame(s->child,&desired)) {
                        dispatch_reason="guest_abstime_writeback_failed";return -1;
                    }
                    printf("{\"event\":\"guest_abstime_verified\",\"call\":%u,\"ticks_ns\":%" PRId64 ",\"only_x0_changed\":true}\n",dispatch_completed,value);
                } else if (!(mach_call ? darwin_encode_mach_return(&saved,(uint32_t)value,&result) : ((operation==372 || operation==20 || operation==5 || operation==463 || operation==197 || operation==366 || (operation==6 && value==0) || ((operation==3 || operation==4 || operation==153) && value>=0) || operation==202 || value==0) ? darwin_encode_bsd_success(&saved,(uint64_t)value,0,&result) : darwin_encode_bsd_error(&saved,darwin_error,&result))) || !darwin_ptrace_commit(&saved,&desired) || (workq_service_apply(s->child,&desired,operation),write_native_frame(s->child,&desired))) { dispatch_reason="bsd_codec_writeback_failed";return -1; }
                dispatch_frame("guest_return_readback",&desired);
                printf("{\"event\":\"%s_committed\",\"operation\":%u,\"call\":%u,\"address\":%" PRIu64 ",\"length\":%" PRIu64 ",\"protection\":%" PRIu64 ",\"value\":%" PRId64 ",\"linux_errno\":%" PRIu64 ",\"darwin_errno\":%u,\"protection_readback\":%s,\"fpsimd_restored\":true,\"tls_unchanged\":true,\"gpr_readback\":true,\"codec_changes_x0_x1_C\":%s}\n",(plat_call?"platform":mach_call?"mach_self":operation==372?"thread_selfid":operation==500?"getentropy":operation==294?"shared_region":operation==366?"bsdthread_register":"mprotect"),operation,dispatch_completed,address,length,protection,value,linux_error,darwin_error,boolean(!mach_call && value==0),boolean(!plat_call && operation!=DISPATCH_MACH_ABSTIME));
                if (plat_call) {
                    /* The callback updates the tracee's copy; keep the tracer's own
                     * expectation so a later code 3 read can be cross-checked. The
                     * v2 dyld stubs are fed from the same value: they must return
                     * this TSD base no matter what TPIDR_EL0 currently holds. */
                    if (plat_code==2) {
                        dispatch_cthread_self=plat_x0;
                        if (dyld_tsd_value_update(s->child,plat_x0)) { dispatch_reason="dyld_tsd_value_refresh_failed";return -1; }
                    }
                }
                if (plat_call) printf("{\"event\":\"platform_selector_committed\",\"call\":%u,\"code\":%u,\"argument\":%" PRIu64 ",\"result\":%" PRId64 ",\"cthread_self\":%" PRIu64 ",\"x0_written\":%s,\"guest_code_unchanged\":true}\n",dispatch_completed,plat_code,plat_x0,value,dispatch_cthread_self,boolean(plat_code==3));
                if (workq_pending && !workq_entry_armed) {
                    workq_entry_armed=workq_entry_arm(s->child,workq_pending_entry,&workq_saved_word);
                    printf("{\"event\":\"guest_workq_entry_armed\",\"ok\":%s,\"entry\":%" PRIu64 ",\"instruction\":%u}\n",boolean(workq_entry_armed),workq_pending_entry,(unsigned)workq_saved_word);
                }
                ++dispatch_completed;stage=D_ENTRY;
            } else if (stage==D_CALLBACK && sig==SIGSYS && si.si_signo==SIGSYS && si.si_code==1 && si.si_arch==AUDIT_ARCH_AARCH64 && si.si_syscall>=0 && si.si_syscall<512 && r.regs[8]==(uint64_t)si.si_syscall && r.pc==(uintptr_t)si.si_call_addr && !authenticate_host_pc(s->child,r.pc) && callback_signals<CALLBACK_SIGNAL_LIMIT && !host_pending && !host_signal_active) {
                signaled_pc=r.pc;signaled_sp=r.sp;signaled_x8=r.regs[8];
                host_signal_active=true;
                ++callback_signals;delivery=SIGSYS;
                printf("{\"event\":\"callback_host_signal_delivery\",\"call\":%u,\"signal\":31,\"source_authenticated\":true,\"original_siginfo_preserved\":true}\n",dispatch_completed);
            } else {
                dispatch_reason=stage==D_ENTRY ? "unknown_guest_signal_retained" : "unrecognized_signal_retained";dispatch_ok=stage==D_ENTRY;return dispatch_ok?0:-1;
            }
        }
        if (resume_dispatch(s,delivery,&status)) { dispatch_reason=expired?"watchdog":"dispatch_resume_or_wait_failed";return -1; }
    }
}
