#pragma once

#include "UnitTest.h"

/// Fleet page dialogs, against local servers.
class FleetDialogTest : public UnitTest
{
    Q_OBJECT

private slots:
    void init() override;
    void cleanup() override;
    void _keptLinesShowWithoutTemplates();
    void _disconnectCountsIncludeWhatIsHeld();
    void _dialogsFitAPhone();
    void _keyboard();
    void _phoneByKeyboardAlone();
    void _removeDeletesWhatTheDialogNamed();
};
