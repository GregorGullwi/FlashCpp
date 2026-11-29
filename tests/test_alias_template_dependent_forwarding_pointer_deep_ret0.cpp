// A forwarding alias chain of 96 levels. Each alias instantiates the previous
// alias as its template argument, so logical alias depth grows linearly while
// every level composes one more pointer around the substituted target.
template<class T>
using P0 = T*;

template<class T>
using P1 = P0<T>*;

template<class T>
using P2 = P1<T>*;

template<class T>
using P3 = P2<T>*;

template<class T>
using P4 = P3<T>*;

template<class T>
using P5 = P4<T>*;

template<class T>
using P6 = P5<T>*;

template<class T>
using P7 = P6<T>*;

template<class T>
using P8 = P7<T>*;

template<class T>
using P9 = P8<T>*;

template<class T>
using P10 = P9<T>*;

template<class T>
using P11 = P10<T>*;

template<class T>
using P12 = P11<T>*;

template<class T>
using P13 = P12<T>*;

template<class T>
using P14 = P13<T>*;

template<class T>
using P15 = P14<T>*;

template<class T>
using P16 = P15<T>*;

template<class T>
using P17 = P16<T>*;

template<class T>
using P18 = P17<T>*;

template<class T>
using P19 = P18<T>*;

template<class T>
using P20 = P19<T>*;

template<class T>
using P21 = P20<T>*;

template<class T>
using P22 = P21<T>*;

template<class T>
using P23 = P22<T>*;

template<class T>
using P24 = P23<T>*;

template<class T>
using P25 = P24<T>*;

template<class T>
using P26 = P25<T>*;

template<class T>
using P27 = P26<T>*;

template<class T>
using P28 = P27<T>*;

template<class T>
using P29 = P28<T>*;

template<class T>
using P30 = P29<T>*;

template<class T>
using P31 = P30<T>*;

template<class T>
using P32 = P31<T>*;

template<class T>
using P33 = P32<T>*;

template<class T>
using P34 = P33<T>*;

template<class T>
using P35 = P34<T>*;

template<class T>
using P36 = P35<T>*;

template<class T>
using P37 = P36<T>*;

template<class T>
using P38 = P37<T>*;

template<class T>
using P39 = P38<T>*;

template<class T>
using P40 = P39<T>*;

template<class T>
using P41 = P40<T>*;

template<class T>
using P42 = P41<T>*;

template<class T>
using P43 = P42<T>*;

template<class T>
using P44 = P43<T>*;

template<class T>
using P45 = P44<T>*;

template<class T>
using P46 = P45<T>*;

template<class T>
using P47 = P46<T>*;

template<class T>
using P48 = P47<T>*;

template<class T>
using P49 = P48<T>*;

template<class T>
using P50 = P49<T>*;

template<class T>
using P51 = P50<T>*;

template<class T>
using P52 = P51<T>*;

template<class T>
using P53 = P52<T>*;

template<class T>
using P54 = P53<T>*;

template<class T>
using P55 = P54<T>*;

template<class T>
using P56 = P55<T>*;

template<class T>
using P57 = P56<T>*;

template<class T>
using P58 = P57<T>*;

template<class T>
using P59 = P58<T>*;

template<class T>
using P60 = P59<T>*;

template<class T>
using P61 = P60<T>*;

template<class T>
using P62 = P61<T>*;

template<class T>
using P63 = P62<T>*;

template<class T>
using P64 = P63<T>*;

template<class T>
using P65 = P64<T>*;

template<class T>
using P66 = P65<T>*;

template<class T>
using P67 = P66<T>*;

template<class T>
using P68 = P67<T>*;

template<class T>
using P69 = P68<T>*;

template<class T>
using P70 = P69<T>*;

template<class T>
using P71 = P70<T>*;

template<class T>
using P72 = P71<T>*;

template<class T>
using P73 = P72<T>*;

template<class T>
using P74 = P73<T>*;

template<class T>
using P75 = P74<T>*;

template<class T>
using P76 = P75<T>*;

template<class T>
using P77 = P76<T>*;

template<class T>
using P78 = P77<T>*;

template<class T>
using P79 = P78<T>*;

template<class T>
using P80 = P79<T>*;

template<class T>
using P81 = P80<T>*;

template<class T>
using P82 = P81<T>*;

template<class T>
using P83 = P82<T>*;

template<class T>
using P84 = P83<T>*;

template<class T>
using P85 = P84<T>*;

template<class T>
using P86 = P85<T>*;

template<class T>
using P87 = P86<T>*;

template<class T>
using P88 = P87<T>*;

template<class T>
using P89 = P88<T>*;

template<class T>
using P90 = P89<T>*;

template<class T>
using P91 = P90<T>*;

template<class T>
using P92 = P91<T>*;

template<class T>
using P93 = P92<T>*;

template<class T>
using P94 = P93<T>*;

template<class T>
using P95 = P94<T>*;

using DeepPointer = P95<int>;

static_assert(__is_same(DeepPointer, int************************************************************************************************));

int main() {
	return 0;
}
