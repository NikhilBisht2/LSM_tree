// Tiny REPL: put/get/del/scan/flush/compact/stats/quit
#include <iostream>
#include "lsm.hpp"

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : "./lsm_data";
  lsm::Options o;
  o.memtable_bytes = 64 * 1024;       // small so you can watch flushes/compactions
  o.level_base_bytes = 256 * 1024;
  auto db = lsm::DB::Open(dir, o);
  std::cout << "LSM engine at " << dir << "  (put k v | get k | del k | scan [a [b]] | flush | compact | stats | quit)\n";
  std::string line;
  while (std::cout << "> " && std::getline(std::cin, line)) {
    std::istringstream is(line);
    std::string cmd, a, b;
    is >> cmd >> a;
    std::getline(is >> std::ws, b);
    if (cmd == "put") { db->Put(a, b); std::cout << "OK\n"; }
    else if (cmd == "get") { std::string v; std::cout << (db->Get(a, &v) ? v : "(not found)") << "\n"; }
    else if (cmd == "del") { db->Delete(a); std::cout << "OK\n"; }
    else if (cmd == "scan") { for (auto& [k, v] : db->Scan(a, b)) std::cout << k << " = " << v << "\n"; }
    else if (cmd == "flush") db->Flush();
    else if (cmd == "compact") db->CompactAll();
    else if (cmd == "stats") std::cout << db->Stats();
    else if (cmd == "quit" || cmd == "exit") break;
    else if (!cmd.empty()) std::cout << "unknown command\n";
  }
}
