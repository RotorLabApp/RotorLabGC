#pragma once

#include "UnitTest.h"

/// G124 picture job: window captures of the fence editor page, light and dark, desktop and phone width, in the
/// states empty, drawn, crossing, waiting, signed, refused and offline. Skipped unless RL_PICTURE_OUT names a
/// folder. Made-up data only; nothing is sent. Run on a CI slot, never on a person's own PC.
class FenceEditorPictureTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _pictures();
    void _realMap();
    void _lastLineCanBeScrolledIntoView();   ///< phone size 390 x 844, every state: the end of the page can be brought into the window
};
