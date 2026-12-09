//
//  main.m
//

#import <Cocoa/Cocoa.h>
#import <Bugsnag/Bugsnag.h>
#include <stdlib.h>

int main(int argc, char* argv[])
{
    // Test runs (client#733) crash on purpose; keep those out of the production reports.
    if (!getenv("INFINIDREAM_DATA_DIR"))
        [Bugsnag start];

    return NSApplicationMain(argc, (const char**)argv);
}
