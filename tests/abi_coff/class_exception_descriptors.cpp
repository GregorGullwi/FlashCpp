namespace coff_eh {
struct Holder {
	struct Base { short small; };
};

template<class T>
struct Failure : Holder::Base {
	T detail;
};

bool matches(const Failure<long long>& failure) {
	try {
		throw failure;
	} catch (const Failure<long long>&) {
		return true;
	} catch (...) {
		return false;
	}
}

void handle_base() {
	try {
		throw Failure<long long>{};
	} catch (const Holder::Base&) {
	}
}
}
