#define _GNU_SOURCE
#include <cuda.h>
#include <infiniband/verbs.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SIZE (2 * 1024 * 1024)
#define ACCESS (IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE)
static void cuda_ok(CUresult r, const char *op) {
    if (r == CUDA_SUCCESS) return;
    const char *name = "unknown";
    cuGetErrorName(r, &name);
    fprintf(stderr, "%s: %s (%d)\n", op, name, r);
    exit(1);
}
#define CUDA(op) cuda_ok((op), #op)
static void fail(const char *op) { perror(op); exit(1); }
static void verbs_ok(int r, const char *op) {
    if (r) { errno = r; fail(op); }
}
static void connect_pair(struct ibv_qp *qp, struct ibv_qp *peer, int port,
                         int index, union ibv_gid gid, struct ibv_port_attr info) {
    struct ibv_qp_attr a = {.qp_state=IBV_QPS_INIT, .qp_access_flags=ACCESS, .port_num=port};
    verbs_ok(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS), "QP INIT");
    a.qp_state = IBV_QPS_RTR;
    a.path_mtu = info.active_mtu;
    a.dest_qp_num = peer->qp_num;
    a.max_dest_rd_atomic = 1;
    a.min_rnr_timer = 12;
    a.ah_attr.port_num = port;
    a.ah_attr.dlid = info.lid;
    a.ah_attr.is_global = 1;
    a.ah_attr.grh.dgid = gid;
    a.ah_attr.grh.sgid_index = index;
    a.ah_attr.grh.hop_limit = 1;
    verbs_ok(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER), "QP RTR");
    a.qp_state = IBV_QPS_RTS;
    a.timeout = 14;
    a.retry_cnt = 3;
    a.max_rd_atomic = 1;
    verbs_ok(ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC), "QP RTS");
}
static void transfer(struct ibv_qp *qp, struct ibv_cq *cq, enum ibv_wr_opcode op,
                     void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    struct ibv_sge sg = {.addr=(uintptr_t)local, .length=SIZE, .lkey=lkey};
    struct ibv_send_wr wr = {.sg_list=&sg, .num_sge=1, .opcode=op, .send_flags=IBV_SEND_SIGNALED};
    wr.wr.rdma.remote_addr = remote;
    wr.wr.rdma.rkey = rkey;
    struct ibv_send_wr *bad;
    verbs_ok(ibv_post_send(qp, &wr, &bad), "ibv_post_send");
    struct ibv_wc wc;
    int n;
    alarm(10);
    do { n = ibv_poll_cq(cq, 1, &wc); } while (n == 0);
    alarm(0);
    if (n < 0) fail("ibv_poll_cq");
    if (wc.status != IBV_WC_SUCCESS) {
        fprintf(stderr, "CQ %s vendor=%u\n", ibv_wc_status_str(wc.status), wc.vendor_err);
        exit(1);
    }
}
static void check(const unsigned char *data, const unsigned char *expected, const char *op) {
    for (size_t i=0; i<SIZE; i++) {
        if (data[i] != expected[i]) {
            fprintf(stderr, "%s mismatch at %zu: %u != %u\n", op, i, data[i], expected[i]);
            exit(1);
        }
    }
    printf("%s PASS %d bytes\n", op, SIZE);
}
int main(int argc, char **argv) {
    if (argc != 5) { fprintf(stderr, "usage: verify host|gpu|cuda|peer|peer-vmm DEVICE PORT GID_INDEX\n"); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    int gpu = strcmp(argv[1], "host") != 0;
    int basic = strcmp(argv[1], "cuda") == 0;
    int vmm = strcmp(argv[1], "peer-vmm") == 0;
    int peer = vmm || strcmp(argv[1], "peer") == 0;
    if (gpu && !basic && !peer && strcmp(argv[1], "gpu")) return 2;
    unsigned char *local = calloc(1,SIZE), *target = calloc(1,SIZE), *expected = malloc(SIZE);
    if (!local || !target || !expected) fail("host allocation");
    for (size_t i=0; i<SIZE; i++) expected[i] = (i * 17 + i / 251) & 255;
    CUdeviceptr ptr = 0;
    CUcontext ctx = NULL;
    CUmemGenericAllocationHandle allocation;
    size_t allocation_size = SIZE;
    int fd = -1;
    if (gpu) {
        Dl_info lib;
        if (!dladdr((void *)cuInit, &lib)) return 1;
        char *path = realpath(lib.dli_fname,NULL), *want = getenv("VERIFY_LIB");
        if (!path) fail("realpath libcuda");
        printf("loaded=%s device=%s\n", path, getenv("CUDA_VISIBLE_DEVICES"));
        if (want && strcmp(want,path)) return 1;
        CUDA(cuInit(0));
        CUdevice dev;
        CUDA(cuDeviceGet(&dev,0));
        int gdr, dmabuf;
        CUDA(cuDeviceGetAttribute(&gdr,CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED,dev));
        CUDA(cuDeviceGetAttribute(&dmabuf,CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED,dev));
        printf("GPU_DIRECT_RDMA_SUPPORTED=%d DMA_BUF_SUPPORTED=%d\n",gdr,dmabuf);
        CUDA(cuCtxCreate(&ctx,0,dev));
        if (vmm) {
            CUmemLocation location = {.type=CU_MEM_LOCATION_TYPE_DEVICE, .id=dev};
            CUmemAllocationProp prop = {.type=CU_MEM_ALLOCATION_TYPE_PINNED, .location=location};
            prop.allocFlags.gpuDirectRDMACapable = 1;
            size_t granularity;
            CUDA(cuMemGetAllocationGranularity(&granularity,&prop,CU_MEM_ALLOC_GRANULARITY_MINIMUM));
            allocation_size = (SIZE + granularity - 1) / granularity * granularity;
            CUDA(cuMemCreate(&allocation,allocation_size,&prop,0));
            CUDA(cuMemAddressReserve(&ptr,allocation_size,0,0,0));
            CUDA(cuMemMap(ptr,allocation_size,0,allocation,0));
            CUmemAccessDesc access = {.location=location, .flags=CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
            CUDA(cuMemSetAccess(ptr,allocation_size,&access,1));
        } else {
            CUDA(cuMemAlloc(&ptr,SIZE));
        }
        if (peer && !vmm) {
            unsigned int synchronous = 1;
            CUDA(cuPointerSetAttribute(&synchronous,CU_POINTER_ATTRIBUTE_SYNC_MEMOPS,ptr));
        }
        CUDA(cuMemcpyHtoD(ptr,expected,SIZE));
        CUDA(cuMemcpyDtoH(local,ptr,SIZE));
        check(local,expected,"CUDA round trip");
        memset(local,0,SIZE);
        if (basic) { CUDA(cuMemFree(ptr)); CUDA(cuCtxDestroy(ctx)); return 0; }
        if (!peer) {
            CUDA(cuMemGetHandleForAddressRange(&fd,ptr,SIZE,CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD,0));
            puts("DMA-BUF export PASS");
        }
    } else memcpy(target,expected,SIZE);
    struct ibv_device **list = ibv_get_device_list(NULL);
    if (!list) fail("ibv_get_device_list");
    struct ibv_context *nic = NULL;
    for (int i=0; list[i]; i++) if (!strcmp(ibv_get_device_name(list[i]),argv[2])) nic=ibv_open_device(list[i]);
    if (!nic) fail("open requested RDMA device");
    struct ibv_pd *pd = ibv_alloc_pd(nic);
    if (!pd) fail("ibv_alloc_pd");
    struct ibv_mr *mr;
    if (peer) {
        mr = ibv_reg_mr(pd,(void *)(uintptr_t)ptr,SIZE,ACCESS);
        if (!mr) fail("ibv_reg_mr(GPU VA)");
    } else if (gpu) {
        mr = ibv_reg_dmabuf_mr(pd,0,SIZE,ptr,fd,ACCESS);
        if (!mr) fail("ibv_reg_dmabuf_mr");
    } else {
        mr = ibv_reg_mr(pd,target,SIZE,ACCESS);
        if (!mr) fail("ibv_reg_mr(target)");
    }
    puts("target MR registration PASS");
    struct ibv_mr *local_mr = ibv_reg_mr(pd,local,SIZE,IBV_ACCESS_LOCAL_WRITE);
    if (!local_mr) fail("ibv_reg_mr(local)");
    struct ibv_cq *cq = ibv_create_cq(nic,8,NULL,NULL,0);
    if (!cq) fail("ibv_create_cq");
    struct ibv_qp_init_attr init = {.qp_type=IBV_QPT_RC,.send_cq=cq,.recv_cq=cq,.cap={.max_send_wr=2,.max_recv_wr=2,.max_send_sge=1,.max_recv_sge=1}};
    struct ibv_qp *a = ibv_create_qp(pd,&init), *b = ibv_create_qp(pd,&init);
    if (!a || !b) fail("ibv_create_qp");
    int port=atoi(argv[3]), index=atoi(argv[4]);
    struct ibv_port_attr info;
    union ibv_gid gid;
    verbs_ok(ibv_query_port(nic,port,&info),"ibv_query_port");
    verbs_ok(ibv_query_gid(nic,port,index,&gid),"ibv_query_gid");
    connect_pair(a,b,port,index,gid,info);
    connect_pair(b,a,port,index,gid,info);
    uint64_t remote = gpu ? ptr : (uintptr_t)target;
    transfer(a,cq,IBV_WR_RDMA_READ,local,local_mr->lkey,remote,mr->rkey);
    check(local,expected,"RDMA READ");
    for (size_t i=0; i<SIZE; i++) local[i] = expected[i] ^= 0xff;
    transfer(a,cq,IBV_WR_RDMA_WRITE,local,local_mr->lkey,remote,mr->rkey);
    if (gpu) { CUDA(cuCtxSynchronize()); CUDA(cuMemcpyDtoH(target,ptr,SIZE)); }
    check(target,expected,"RDMA WRITE");
    verbs_ok(ibv_destroy_qp(a),"destroy QP A");
    verbs_ok(ibv_destroy_qp(b),"destroy QP B");
    verbs_ok(ibv_dereg_mr(mr),"deregister target");
    verbs_ok(ibv_dereg_mr(local_mr),"deregister local");
    if (fd >= 0) close(fd);
    if (vmm) {
        CUDA(cuMemUnmap(ptr,allocation_size));
        CUDA(cuMemAddressFree(ptr,allocation_size));
        CUDA(cuMemRelease(allocation));
    } else if (gpu) CUDA(cuMemFree(ptr));
    if (gpu) CUDA(cuCtxDestroy(ctx));
    verbs_ok(ibv_destroy_cq(cq),"destroy CQ");
    verbs_ok(ibv_dealloc_pd(pd),"deallocate PD");
    verbs_ok(ibv_close_device(nic),"close device");
    ibv_free_device_list(list);
    free(local); free(target); free(expected);
    return 0;
}
