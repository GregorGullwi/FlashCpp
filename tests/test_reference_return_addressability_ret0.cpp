// Behavior guard: reference returns must name the original storage for namespace
// globals, static data members, member templates, nested member-owned classes,
// and function-local statics. On the shared Linux runner this passes on the
// parent too; the discriminating stale-LValueInfo failure is MSVC/COFF-only and
// is covered by Windows CI. Keep this reduced and free of standard headers.

namespace Storage {
char narrow = 11;
short middle = 22;
long long wide = 33;

char& plainNarrow() {
	return narrow;
}

long long& plainWide() {
	return wide;
}
}

long long member_template_global = 77;

struct Accessors {
	template<class T>
	long long& fromGlobal() {
		return Storage::wide;
	}

	template<class T>
	long long& fromUnqualifiedTemplate() {
		return member_template_global;
	}

	template<class T>
	static T& fromOwnedStatic() {
		return owned;
	}

	static long long owned;
};

long long Accessors::owned = 44;

struct Outer {
	struct Inner {
		static short middle;
		static short& fromNested() {
			return middle;
		}
	};
};

short Outer::Inner::middle = 55;

char& fromStaticLocal() {
	static char value = 66;
	return value;
}

int main() {
	Storage::plainNarrow() = 12;
	if (Storage::narrow != 12) {
		return 1;
	}
	Storage::plainWide() = 34;
	if (Storage::wide != 34) {
		return 2;
	}

	Accessors accessors;
	accessors.fromGlobal<short>() = 35;
	if (Storage::wide != 35) {
		return 3;
	}
	Accessors::fromOwnedStatic<long long>() = 45;
	if (Accessors::owned != 45) {
		return 4;
	}
	Accessors::fromUnqualifiedTemplate<char>() = 78;
	if (member_template_global != 78) {
		return 5;
	}
	Outer::Inner::fromNested() = 56;
	if (Outer::Inner::middle != 56) {
		return 6;
	}
	fromStaticLocal() = 67;
	if (fromStaticLocal() != 67) {
		return 7;
	}

	short& qualified_ref = Storage::middle;
	qualified_ref = 23;
	if (Storage::middle != 23) {
		return 8;
	}
	return 0;
}
