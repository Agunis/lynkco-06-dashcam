#ifndef EVS_PROXY_STATE_REPORT_H
#define EVS_PROXY_STATE_REPORT_H

// 代理层 -> 记录进程的状态上报（抽象 socket，跨进程无需文件权限）
// 内容：v=<当前连着相机的厂商客户端数>
void reportVendorEvsClients(int count);

// 当前厂商客户端数量（代理内部维护）
int vendorEvsClientCount();
void vendorEvsClientAdd();
void vendorEvsClientRemove();

#endif
