// Selecting the explicitly defaulted copy of a typedef inline aggregate whose
// subobject copy is deleted must diagnose DeletedCopyConstructor (#1316) at the
// copy expression. Mixed native widths and an alias keep the classifier on the
// general subobject walk.
struct WideNoCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideNoCopy() : wide(0), narrow(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

using WideNoCopyAlias = WideNoCopy;

typedef struct DeletedDefaultedAgg {
	unsigned int head;
	WideNoCopyAlias value;
	DeletedDefaultedAgg() : head(0), value() {}
	DeletedDefaultedAgg(const DeletedDefaultedAgg&) = default;
} DeletedDefaultedAgg;

int main() {
	DeletedDefaultedAgg source;
	DeletedDefaultedAgg copy(source);
	return static_cast<int>(copy.head);
}
