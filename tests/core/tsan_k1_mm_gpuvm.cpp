#include "harness.h"
#include <thread>
#include <vector>
#include <atomic>
#include <stdio.h>
using namespace phx; using namespace phx::test; using namespace phx::mm;
int main(){SimDev d;d.budget.setCapMb(64);d.budget.setCompositorReserveMb(16);BoTable*t=d.newTable();std::atomic<bool>go{true};std::vector<std::thread> th;for(int k=0;k<4;k++)th.emplace_back([&]{while(go.load()){BoHandle h{};uint64_t s;uint32_t dm,bi;if(t->create(BoCreateIn{4096,4096,kDomainGtt,0},&h,&s,&dm,&bi)==Status::Ok){t->setReclaimable(h.slot(),true);t->free(h.slot(),0);}t->reclaimIdle(0);t->reap(false);}});std::this_thread::sleep_for(std::chrono::milliseconds(20));go.store(false);for(auto&x:th)x.join();t->closeAll();CHECK_EQ(t->stats().liveBos,0u);SimDev::deleteTable(t);d.expectNoLeaks();printf("tsan_k1_mm_gpuvm: OK\n");return 0;}
