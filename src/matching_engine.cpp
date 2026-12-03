#include "matching_engine.hpp"
#include "matching_core.hpp"

void matchOrders(LimitOrderBook& lob,
                 std::vector<std::unique_ptr<Bot>>& /*bots*/,
                 std::unordered_map<std::string, Bot*>& botIndex,
                 std::string& tradeBuffer,
                 int timestep) {
    matching::matchBook(lob, botIndex, tradeBuffer, timestep);
}