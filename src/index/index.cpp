#include <map>
#include <mutex>

class PrimaryIndex {
    // Maps ID (Primary Key) to Byte Offset in .data file
    std::map<int, long> indexMap; 
    std::mutex idxMutex;

public:
    void insert(int key, long offset) {
        std::lock_guard<std::mutex> lock(idxMutex);
        indexMap[key] = offset;
    }

    long getOffset(int key) {
        std::lock_guard<std::mutex> lock(idxMutex);
        if (indexMap.find(key) == indexMap.end()) return -1;
        return indexMap[key];
    }
};