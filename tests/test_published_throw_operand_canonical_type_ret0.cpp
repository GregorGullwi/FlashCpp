// Reduced, non-standard-library regression for throw operand publication.
// A namespace enum must survive lowering both when an enumerator is thrown
// directly and when a variable of that enum lowers as its underlying integer.
// The integer and mixed-width struct throws are controls. MSVC catches the enum
// by alias, so a lost enum descriptor fails the test on Windows CI. The ELF
// backend cannot match enum typeinfo here, so ELF uses a catch-all guard.
namespace published_throw_operand {
enum class Flag : unsigned short { ready = 7, stopped = 9 };
using FlagAlias = Flag;

struct Mixed {
	char small;
	long long wide;
	short middle;
};

int classify(int selector) {
	int marker = -1;
	try {
		if (selector == 0) {
			marker = 1;
			throw Flag::ready;
		}
		if (selector == 1) {
			Flag local = Flag::stopped;
			marker = 2;
			throw local;
		}
		if (selector == 2) {
			throw 17;
		}
		throw Mixed{1, 2LL, 3};
#ifdef _MSC_VER
	} catch (const FlagAlias& caught) {
		if (selector == 0 && caught == Flag::ready) {
			return 0;
		}
		if (selector == 1 && caught == Flag::stopped) {
			return 0;
		}
		return 1;
#endif
	} catch (int value) {
		return selector == 2 && value == 17 ? 0 : 2;
	} catch (const Mixed& value) {
		return selector == 3 && value.wide == 2LL ? 0 : 3;
	} catch (...) {
		if (selector == 0) {
			return marker == 1 ? 0 : 4;
		}
		if (selector == 1) {
			return marker == 2 ? 0 : 5;
		}
		return 9;
	}
}
}

int main() {
	int result = 0;
	result |= published_throw_operand::classify(0);
	result |= published_throw_operand::classify(1);
	result |= published_throw_operand::classify(2);
	result |= published_throw_operand::classify(3);
	return result;
}
