#include "../contrib/prb-mrc/test/prb-mrc-tests.h"

#include <iostream>

int
main()
{
    try
    {
        ns3::PrbMrcTestAccessor::RunAll();
        std::cout << "ALL 25 PRB-MRC C++ WHITE-BOX UNIT TESTS PASSED.\n";
        return 0;
    }
    catch (const std::exception& ex)
    {
        std::cerr << ex.what() << "\n";
        return 1;
    }
}
