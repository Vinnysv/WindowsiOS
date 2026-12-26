// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Ref {
using namespace std;
using u32=uint32_t;
constexpr int MiB=1024*1024;
static volatile u32 sink;
static bool deep;
static map<string,double> numbers;
static double now() {
    return chrono::duration<double>(chrono::steady_clock::now().time_since_epoch()).count();
}
static void record(const char *key,double value,const char*) { numbers[key]=value; }
#include "work.inc"

// Same seeds, eight tiles per clock check, wall-time windows and thread
// joining boundary as QuickBench. No requests to pin a worker to a core.
static double rate(unsigned n) {
    struct Score { unsigned count=0; u32 sum=0; };
    vector<Score> scores(n);
    vector<thread> pool;
    mutex mutex_;
    condition_variable gate;
    double start=0;
    for(unsigned i=0;i<n;++i) {
        pool.emplace_back([&,i] {
            unique_lock<mutex> g(mutex_);
            gate.wait(g,[&]{return start>0;});
            double limit=start+(deep?1.0:0.40);
            g.unlock();
            Score s;
            do {
                for(int j=0;j<8;++j) s.sum+=tile(i*1000000u + ++s.count);
            }while(now()<limit);
            scores[i]=s;
        });
    }
    { lock_guard<mutex> g(mutex_); start=now(); }
    gate.notify_all();
    for(auto& t:pool)t.join();
    double elapsed=now()-start;
    unsigned count=0;
    for(auto& s:scores){ count+=s.count; sink^=s.sum; }
    return count/elapsed;
}
static string measure(bool repeated, unsigned cores, string &csv) {
    deep=repeated;
    csv="sample,metric,value,unit\n0,platform,iOS native,text\n0,benchmark,1.1,text\n";
    csv+=string("0,mode,")+(deep?"deep":"quick")+",text\n";
    csv+="0,logical_cpus,"+to_string(cores)+",threads\n";
    const int passes=deep?3:1;
    map<string,vector<double>> all;
    vector<unsigned> counts={1,4,5,6};
    if(cores>6&&cores<=16) counts.push_back(cores);
    sink=tile(1);
    auto save=[&](int pass,const string& key,double value) {
        string unit=key=="ram_copy"?"MiB/s":key=="ram_dependent_read"?"ns/access":"tiles/s";
        csv+=to_string(pass)+","+key+","+to_string(value)+","+unit+"\n";
    };
    for(int p=1;p<=passes;p++){
        numbers.clear();
        // Keep Quick's first two workloads aligned with the guest.
        if(deep && p==2) reverse(counts.begin(),counts.end());
        if(deep && p==3) rotate(counts.begin(),counts.begin()+counts.size()/2,counts.end());
        for(auto n:counts) numbers["cpu_"+to_string(n)]=rate(n);
        memoryTest();
        for(auto& row:numbers){
            save(p,row.first,row.second);
            all[row.first].push_back(row.second);
        }
    }
    string summary;
    for(auto& row:all) {
        sort(row.second.begin(),row.second.end());
        auto middle=row.second[row.second.size()/2];
        if(deep) save(-1,row.first,middle);
        char line[100];
        if(row.first=="ram_copy") snprintf(line,sizeof(line),"RAM copy     %9.1f MiB/s\n",middle);
        else if(row.first=="ram_dependent_read") snprintf(line,sizeof(line),"RAM read     %9.1f ns\n",middle);
        else snprintf(line,sizeof(line),"%s worker%s    %9.1f tiles/s\n",row.first.substr(4).c_str(),row.first=="cpu_1"?" ":"s",middle);
        summary+=line;
    }
    return summary;
}
}
