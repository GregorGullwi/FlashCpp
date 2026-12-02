// Two different conversion operators yield two user-defined sequences to the
// same overload set. Their canonical signature identities differ, so neither
// second sequence may break the tie: the call must stay ambiguous.
struct Root {
	int root;
};

template<class T>
struct Middle : Root {
	T middle;
};

struct Source {
	Root* root_pointer;
	Middle<long long>* middle_pointer;
	operator Root*() const { return root_pointer; }
	operator Middle<long long>*() const { return middle_pointer; }
};

int pick(Root* value) { return value->root; }
int pick(Middle<long long>* value) { return static_cast<int>(value->middle); }

int main() {
	Middle<long long> middle{};
	middle.root = 5;
	middle.middle = 23;
	Source source{&middle, &middle};
	return pick(source);
}
