#include "gcs_backend.hpp"
#include <cassert>
#include <cstring>
int main() {
    bucket::gcs::ObjectMetadata m;
    const char *ok =
        R"({"name":"invoices/a","size":"123","generation":"12345678901234567890","contentType":"application/json"})";
    assert(bucket::gcs::ParseMetadata(ok, std::strlen(ok), m));
    assert(m.name == "invoices/a" && m.size == 123 && m.content_type == "application/json");
    std::vector<bucket::gcs::ObjectMetadata> items;
    std::string next;
    const char *list =
        R"({"items":[{"name":"invoices/a","size":"3","generation":"7"}],"nextPageToken":"token"})";
    assert(bucket::gcs::ParseList(list, std::strlen(list), items, next));
    assert(items.size() == 1 && items[0].size == 3 && next == "token");
    const char *bad = R"({"name":"x","size":"18446744073709551616","generation":"1"})";
    assert(!bucket::gcs::ParseMetadata(bad, std::strlen(bad), m));
    bad = R"({"name":"x","size":"0","generation":"0"})";
    assert(!bucket::gcs::ParseMetadata(bad, std::strlen(bad), m));
    bad = R"({"name":"x","name":"y","size":"0","generation":"1"})";
    assert(!bucket::gcs::ParseMetadata(bad, std::strlen(bad), m));
}
