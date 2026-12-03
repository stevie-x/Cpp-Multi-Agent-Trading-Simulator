#include "flat_matching_engine.hpp"
#include "matching_core.hpp"

void matchOrdersFlat(FlatOrderBook& lob,
                     std::vector<std::unique_ptr<Bot>>& /*bots*/,
                     std::unordered_map<std::string, Bot*>& botIndex,
                     std::string& tradeBuffer,
                     int timestep) {
    matching::matchBook(lob, botIndex, tradeBuffer, timestep);
}