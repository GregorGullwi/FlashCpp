// A rejected default-template-argument probe runs through a frontend scratch
// transaction. Results published before the probe must survive the rollback,
// and later expressions must still read their own result from the arena even
// when a discarded probe published and retired records in between. The second
// half reuses the same operator shapes after a failed deduction so a stale
// handle cannot silently supply the wrong type or value.
struct arena_rollback_owner {
	long value;
};

long arena_rollback_published = 40 + 2;

template <class T>
T arena_rollback_add(T lhs, T rhs) {
	return lhs + rhs;
}

template <class Probe, class U = decltype(Probe::absent)>
int arena_rollback_rejected(Probe) {
	return 1;
}

int arena_rollback_rejected(arena_rollback_owner) {
	return 7;
}

int main() {
	arena_rollback_owner owner{40};
	const long still_published = arena_rollback_add(arena_rollback_published, 0);
	const int selected_after_rollback = arena_rollback_rejected(owner);
	if (still_published != 42 || selected_after_rollback != 7) {
		return 1;
	}

	short narrow = 1;
	long long wide = 2;
	auto combined = narrow + wide + arena_rollback_add(0, 0);
	if (sizeof(combined) != sizeof(long long) || combined != 3) {
		return 2;
	}

	if (sizeof(narrow == wide) != sizeof(bool) || !(narrow < wide)) {
		return 3;
	}
	return 0;
}
