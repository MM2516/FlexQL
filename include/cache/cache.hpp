#include <list>
#include <unordered_map>
#include <vector>
#include <string>

class RowCache {
    size_t capacity;
    std::list<std::pair<int, std::vector<std::string>>> dq; // Key, Row Data
    std::unordered_map<int, std::list<std::pair<int, std::vector<std::string>>>::iterator> map;

public:
    RowCache(size_t cap) : capacity(cap) {}

    void put(int key, std::vector<std::string> row) {
        if (map.find(key) != map.end()) {
            dq.erase(map[key]);
        } else if (dq.size() == capacity) {
            int last = dq.back().first;
            dq.pop_back();
            map.erase(last);
        }
        dq.push_front({key, row});
        map[key] = dq.begin();
    }
    
    // Returns empty vector if not found
    std::vector<std::string> get(int key) {
        if (map.find(key) == map.end()) return {};
        auto row = (*map[key]).second;
        put(key, row); // Refresh position
        return row;
    }
};