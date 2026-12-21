// Deliberately identical declarations and names to first.cpp, with different
// values. Distinct translation-unit-local storage must keep both results.
namespace {
struct Record {
	long long wide;
	short narrow;
};

int shared_name = 44;
Record shared_record = {55, 66};
template <class T>
T shared_template = T{};
}

int second_anonymous_data_value() {
	return shared_name + static_cast<int>(shared_record.wide) + shared_record.narrow + shared_template<int>;
}
