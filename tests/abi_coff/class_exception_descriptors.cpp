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

enum class Phase : unsigned short { ready = 7 };
enum class State : unsigned short { ready = 7 };
using PhaseAlias = Phase;

int match_enum(bool direct) {
	Phase phase = Phase::ready;
	try {
		if (direct) {
			throw Phase::ready;
		}
		throw phase;
	} catch (State) {
		return 1;
	} catch (const PhaseAlias& caught) {
		return caught == Phase::ready ? 0 : 2;
	} catch (...) {
		return 3;
	}
}
}
