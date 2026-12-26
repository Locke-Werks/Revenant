#include <string>
#include <utility>
#include <vector>

#include "tests/gateway/support/cases.h"
#include "tools/gateway/parts/images/part.h"

namespace revenant::gateway::fixtures {

void add_images(Cases& cases)
{
    ImageItem photo;
    photo.image = 1;
    photo.vrx = 3;
    photo.decoder = "sstv";
    photo.mode = "Robot 36";
    photo.width = 320;
    photo.height = 240;
    photo.colour = rpc::ImageColour::Rgb888;
    photo.at_ms = kNoonNs / 1'000'000;
    photo.complete = true;

    ImageItem fax;
    fax.image = 2;
    fax.vrx = 4;
    fax.decoder = "wefax";
    fax.mode = "IOC 576";
    fax.width = 1810;
    fax.height = 412;
    fax.at_ms = photo.at_ms + 60'000;

    ImageItem wide = photo;
    wide.image = 3;
    wide.vrx = 0;
    wide.decoder = "example_wideband";
    wide.mode = "";

    const auto listed = [&cases](std::string name, const std::vector<ImageItem>& items) {
        cases.commands.push_back({std::move(name), "listImages", "{}", images_json(items), {}});
    };
    listed("listImages", {photo, fax});
    listed("listImages, nothing kept", {});
    listed("listImages, with vrx and complete", {photo});
    listed("listImages, without complete while rows are still coming", {fax});
    listed("listImages, without vrx from the whole band", {wide});
    cases.valid("getImage", R"({"image":1})", image_json(1));
    cases.valid("clearImages", "{}");
    cases.invalid("getImage without a picture", "getImage", "{}");
    cases.invalid("getImage of picture 0", "getImage", R"({"image":0})");
    cases.invalid("getImage by name", "getImage", R"({"image":"1"})");

    cases.event("image opened, without height and complete", image_event(fax));
    cases.event("image closed complete, with height", image_event(photo));
    fax.complete = false;
    cases.event("image closed broken off, with height", image_event(fax));
    cases.event("image closed, without vrx from the whole band", image_event(wide));
    wide.complete.reset();
    cases.event("image opened, without vrx from the whole band", image_event(wide));
}

}  // namespace revenant::gateway::fixtures
