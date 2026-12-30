// Which vehicle is driven, by the game's own name (src/vehicles.h).
#include <string>
#include "vehicles.h"
#include "test.h"

TEST(vehicles_known_by_the_games_name) {
    vehicles::List l;
    CHECK(l.find("truck") == 0 && l.find("large_loader") == 1 && l.find("hauler") == 2 && l.find("dozer") == 3 && l.find("excavator") == 4);
    CHECK(l.find("hooklift") == 5 && l.find("dirtbike") == 6 && l.find("compactor") == 8);
    CHECK(l.find("large_loader_2") == 1 && l.find("dozer_13") == 3);
    CHECK(l.find("walker") == -1 && l.find("walker_8") == -1 && l.find("") == -1);
    CHECK(l.count() == vehicles::kKnown);
    CHECK(vehicles::ridden(l.find("dirtbike")) && vehicles::ridden(l.find("snowmobile")) && !vehicles::ridden(l.find("dozer")) && !vehicles::ridden(-1));
    CHECK(std::string(l.id(1)) == "loaders" && std::string(l.name(5)) == "Hooklift truck" && std::string(l.name(-1)).empty() && std::string(l.id(99)).empty());
}
TEST(vehicles_of_mods_keep_their_place) {
    vehicles::List l;
    const int a = l.find("big_crane_2"), b = l.find("t800");
    CHECK(a == vehicles::kKnown && b == a + 1 && l.find("big_crane") == a && l.find("t800_3") == b);
    CHECK(std::string(l.id(a)) == "big_crane" && std::string(l.name(a)) == "Big crane" && l.modded() == "big_crane,t800");
    vehicles::List next;  // the next start, from the ini; read twice
    next.readModded(l.modded());
    next.readModded(l.modded());
    CHECK(next.find("t800") == b && next.count() == l.count());
    next.readModded("");
    next.readModded(",,walker,");
    CHECK(next.count() == l.count());
}
TEST(vehicles_of_mods_run_out_of_places_quietly) {
    vehicles::List l;
    CHECK(l.find("Bad=Name") == -1 && l.find("a b") == -1 && l.find(std::string(200, 'x')) == -1);
    for (int i = 0; i < vehicles::kModded; i++) CHECK(l.find("m" + std::string(1, (char)('a' + i))) == vehicles::kKnown + i);
    CHECK(l.find("one_too_many") == -1 && l.count() == vehicles::kAll && l.find("mb") == vehicles::kKnown + 1);
}
