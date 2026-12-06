#pragma once
// Which camera situation each camera position object (camdata.h) belongs to, and its vanilla numbers.
//
// The game builds a camera record's IdealOffsetData objects one after another, in the record's file order, so in
// address order the objects form runs that match the records' array sequences (reference doc, section 6b). Identify()
// lines up every record's sequence, as vanilla has it and as each known camera mod ships it (camrecords_data.h,
// written by tools/make_camera_records.py), with the objects. A labelled object knows its record (e.g. ACD_Ground,
// the situation running and sneaking use), its place in it, which camera mod's numbers it holds, and the vanilla
// numbers for that place, even where a camera mod used the same numbers for two situations.
#include <string>
#include <vector>

namespace camrecords {

struct Label {
    int record = -1;   // -1 = not identified
    int array = -1;    // place in the record (0-based, file order)
    int variant = -1;  // whose numbers it holds: 0 vanilla, then the known camera mods (VariantName)
    bool Known() const { return record >= 0; }
};

struct Summary {
    int objects = 0, labelled = 0, records = 0;  // records with at least one object
    std::vector<int> perVariant;                  // labelled objects holding each variant's numbers
    double ms = 0;
};

// Labels objects given in address order, each as the 36 numbers the game loaded (not numbers a mod wrote).
std::vector<Label> Identify(const std::vector<const float*>& objects, Summary* summary = nullptr);

int Variants();
const char* VariantName(int variant);
const char* RecordName(int record);
std::string Describe(const Label& label);  // "ACD_Ground#12" or "?"

// The vanilla numbers at a labelled object's place, if `numbers` are still the ones it was labelled by (else nullptr).
const float* VanillaAt(const Label& label, const float* numbers);
// For an object without a label: the vanilla numbers every place holding exactly these numbers agrees on, in any
// known variant (nullptr if none, or if they disagree: a camera mod used them for two situations).
const float* VanillaByContent(const float* numbers);

}  // namespace camrecords
