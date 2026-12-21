// Same-spelled anonymous-namespace data in two translation units. Each unnamed
// namespace is a distinct namespace, so its data must stay in that unit: an
// external or merged symbol would alias one unit's writes/reads to the other.
namespace {
struct Record {
	long long wide;
	short narrow;
};

int shared_name = 11;
Record shared_record = {22, 33};
template <class T>
T shared_template = T{};
}

int first_anonymous_data_value() {
	return shared_name + static_cast<int>(shared_record.wide) + shared_record.narrow + shared_template<int>;
}
