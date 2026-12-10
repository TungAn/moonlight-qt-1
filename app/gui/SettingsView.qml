import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.2
import QtQuick.Window 2.2

import StreamingPreferences 1.0
import ComputerManager 1.0
import NetworkBuffers 1.0
import PyroWaveCalibrator 1.0
import SdlGamepadKeyNavigation 1.0
import SystemProperties 1.0

Flickable {
    id: settingsPage
    objectName: qsTr("Settings")

    signal languageChanged()

    function selectModelValue(comboBox, listModel, value) {
        for (var i = 0; i < listModel.count; i++) {
            if (listModel.get(i).val === value) {
                comboBox.currentIndex = i
                comboBox.recalculateWidth()
                return
            }
        }
        comboBox.currentIndex = 0
    }

    function synchronizeProfileControls() {
        profileComboBox.reinitialize()
        resolutionComboBox.syncFromPreferences()
        fpsComboBox.reinitialize()
        windowModeComboBox.reinitialize()
        selectModelValue(audioComboBox, audioListModel, StreamingPreferences.audioConfig)
        selectModelValue(audioQualityComboBox, audioQualityListModel, StreamingPreferences.audioQuality)
        selectModelValue(micEchoComboBox, micEchoListModel, StreamingPreferences.micEchoCancel)
        selectModelValue(decoderComboBox, decoderListModel, StreamingPreferences.videoDecoderSelection)
        selectModelValue(codecComboBox, codecListModel, StreamingPreferences.videoCodecConfig)
        selectModelValue(rendererComboBox, rendererListModel, StreamingPreferences.rendererSelection)
        slider.value = StreamingPreferences.bitrateKbps
    }

    Connections {
        target: StreamingPreferences
        onProfileLoaded: settingsPage.synchronizeProfileControls()
        onProfilesChanged: profileComboBox.reinitialize()
        onActiveProfileChanged: profileComboBox.reinitialize()
    }

    boundsBehavior: Flickable.OvershootBounds

    contentWidth: settingsColumn1.width > settingsColumn2.width ? settingsColumn1.width : settingsColumn2.width
    contentHeight: settingsColumn1.height > settingsColumn2.height ? settingsColumn1.height : settingsColumn2.height

    ScrollBar.vertical: ScrollBar {
        anchors {
            left: parent.right
            leftMargin: -10
        }
    }

    function isChildOfFlickable(item) {
        while (item) {
            if (item.parent === contentItem) {
                return true
            }

            item = item.parent
        }
        return false
    }

    NumberAnimation on contentY {
        id: autoScrollAnimation
        duration: 100
    }

    Window.onActiveFocusItemChanged: {
        var item = Window.activeFocusItem
        if (item) {
            // Ignore non-child elements like the toolbar buttons
            if (!isChildOfFlickable(item)) {
                return
            }

            // Map the focus item's position into our content item's coordinate space
            var pos = item.mapToItem(contentItem, 0, 0)

            // Ensure some extra space is visible around the element we're scrolling to
            var scrollMargin = height > 100 ? 50 : 0

            if (pos.y - scrollMargin < contentY) {
                autoScrollAnimation.from = contentY
                autoScrollAnimation.to = Math.max(pos.y - scrollMargin, 0)
                autoScrollAnimation.start()
            }
            else if (pos.y + item.height + scrollMargin > contentY + height) {
                autoScrollAnimation.from = contentY
                autoScrollAnimation.to = Math.min(pos.y + item.height + scrollMargin - height, contentHeight - height)
                autoScrollAnimation.start()
            }
        }
    }

    NetworkBuffers { id: networkBuffers; packetSize: StreamingPreferences.packetSize }
    PyroWaveCalibrator { id: networkCalibration }

    StackView.onActivated: {
        // This enables Tab and BackTab based navigation rather than arrow keys.
        // It is required to shift focus between controls on the settings page.
        networkBuffers.refresh()
        SdlGamepadKeyNavigation.setUiNavMode(true)

        // Highlight the first item if a gamepad is connected
        if (SdlGamepadKeyNavigation.getConnectedGamepads() > 0) {
            profileComboBox.forceActiveFocus(Qt.TabFocus)
        }
    }

    StackView.onDeactivating: {
        SdlGamepadKeyNavigation.setUiNavMode(false)

        // Save the prefs so the Session can observe the changes
        StreamingPreferences.save()
    }

    Component.onDestruction: {
        // Also save preferences on destruction, since we won't get a
        // deactivating callback if the user just closes Moonlight
        StreamingPreferences.save()
    }

    Column {
        padding: 10
        id: settingsColumn1
        width: settingsPage.width / 2
        spacing: 15

        GroupBox {
            id: profileSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Streaming Profile") + "</font>"
            font.pointSize: 12

            ColumnLayout {
                anchors.fill: parent
                spacing: 8

                AutoResizingComboBox {
                    id: profileComboBox
                    Layout.fillWidth: true
                    model: StreamingPreferences.profileNames

                    function reinitialize() {
                        var ids = StreamingPreferences.profileIds
                        currentIndex = 0
                        for (var i = 0; i < ids.length; i++) {
                            if (ids[i] === StreamingPreferences.activeProfileId) {
                                currentIndex = i
                                break
                            }
                        }
                        recalculateWidth()
                    }

                    Component.onCompleted: reinitialize()

                    onActivated: {
                        var ids = StreamingPreferences.profileIds
                        if (currentIndex >= 0 && currentIndex < ids.length &&
                                !StreamingPreferences.activateProfile(ids[currentIndex])) {
                            profileErrorDialog.text = StreamingPreferences.lastProfileError
                            profileErrorDialog.open()
                            reinitialize()
                        }
                    }
                }

                GridLayout {
                    Layout.fillWidth: true
                    columns: width < 420 ? 2 : 4

                    Button {
                        text: qsTr("New")
                        Layout.fillWidth: true
                        onClicked: profileNameDialog.openForCreate()
                    }
                    Button {
                        text: qsTr("Duplicate")
                        Layout.fillWidth: true
                        onClicked: profileNameDialog.openForDuplicate()
                    }
                    Button {
                        text: qsTr("Rename")
                        Layout.fillWidth: true
                        enabled: StreamingPreferences.activeProfileId !== "default"
                        onClicked: profileNameDialog.openForRename()
                    }
                    Button {
                        text: qsTr("Delete")
                        Layout.fillWidth: true
                        enabled: StreamingPreferences.activeProfileId !== "default"
                        onClicked: deleteProfileDialog.open()
                    }
                }
            }
        }

        NavigableDialog {
            id: profileNameDialog
            property int operation: 0
            property string promptText
            standardButtons: Dialog.Ok | Dialog.Cancel

            function openForCreate() {
                operation = 0
                promptText = qsTr("Enter a name for the new profile:")
                profileNameField.text = ""
                open()
            }
            function openForDuplicate() {
                operation = 1
                promptText = qsTr("Enter a name for the duplicated profile:")
                profileNameField.text = qsTr("%1 Copy").arg(StreamingPreferences.activeProfileName)
                open()
            }
            function openForRename() {
                operation = 2
                promptText = qsTr("Enter a new name for this profile:")
                profileNameField.text = StreamingPreferences.activeProfileName
                open()
            }

            onOpened: {
                profileNameField.selectAll()
                profileNameField.forceActiveFocus()
            }

            onAccepted: {
                var success
                if (operation === 0) {
                    success = StreamingPreferences.createProfile(profileNameField.text)
                } else if (operation === 1) {
                    success = StreamingPreferences.duplicateProfile(StreamingPreferences.activeProfileId,
                                                                    profileNameField.text)
                } else {
                    success = StreamingPreferences.renameProfile(StreamingPreferences.activeProfileId,
                                                                 profileNameField.text)
                }
                if (!success) {
                    profileErrorDialog.text = StreamingPreferences.lastProfileError
                    profileErrorDialog.open()
                }
            }

            ColumnLayout {
                Label {
                    text: profileNameDialog.promptText
                    wrapMode: Text.Wrap
                    Layout.maximumWidth: 400
                }
                TextField {
                    id: profileNameField
                    Layout.fillWidth: true
                    maximumLength: 64
                    Keys.onReturnPressed: profileNameDialog.accept()
                    Keys.onEnterPressed: profileNameDialog.accept()
                }
            }
        }

        NavigableMessageDialog {
            id: deleteProfileDialog
            standardButtons: Dialog.Yes | Dialog.No
            text: qsTr("Delete the profile \"%1\"? This cannot be undone.")
                  .arg(StreamingPreferences.activeProfileName)
            onAccepted: {
                if (!StreamingPreferences.deleteProfile(StreamingPreferences.activeProfileId)) {
                    profileErrorDialog.text = StreamingPreferences.lastProfileError
                    profileErrorDialog.open()
                }
            }
        }

        NavigableMessageDialog {
            id: profileErrorDialog
            standardButtons: Dialog.Ok
        }

        GroupBox {
            id: basicSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Basic Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: resFPStitle
                    text: qsTr("Resolution and FPS")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    id: resFPSdesc
                    text: qsTr("Setting values too high for your PC or network connection may cause lag, stuttering, or errors.")
                    font.pointSize: 9
                    wrapMode: Text.Wrap
                }

                Row {
                    spacing: 5
                    width: parent.width

                    AutoResizingComboBox {
                        property int lastIndexValue

                        function addDetectedResolution(friendlyNamePrefix, rect) {
                            var indexToAdd = 0
                            for (var j = 0; j < resolutionComboBox.count; j++) {
                                var existing_width = parseInt(resolutionListModel.get(j).video_width);
                                var existing_height = parseInt(resolutionListModel.get(j).video_height);

                                if (rect.width === existing_width && rect.height === existing_height) {
                                    // Duplicate entry, skip
                                    indexToAdd = -1
                                    break
                                }
                                else if (rect.width * rect.height > existing_width * existing_height) {
                                    // Candidate entrypoint after this entry
                                    indexToAdd = j + 1
                                }
                            }

                            // Insert this display's resolution if it's not a duplicate
                            if (indexToAdd >= 0) {
                                resolutionListModel.insert(indexToAdd,
                                                           {
                                                               "text": friendlyNamePrefix+" ("+rect.width+"x"+rect.height+")",
                                                               "video_width": ""+rect.width,
                                                               "video_height": ""+rect.height,
                                                               "is_custom": false
                                                           })
                            }
                        }

                        function syncFromPreferences() {
                            for (var i = resolutionListModel.count - 1; i >= 0; i--) {
                                if (resolutionListModel.get(i).is_custom) {
                                    resolutionListModel.remove(i)
                                }
                            }

                            var selectedIndex = -1
                            for (var j = 0; j < resolutionListModel.count; j++) {
                                if (StreamingPreferences.width === parseInt(resolutionListModel.get(j).video_width) &&
                                        StreamingPreferences.height === parseInt(resolutionListModel.get(j).video_height)) {
                                    selectedIndex = j
                                    break
                                }
                            }

                            if (selectedIndex < 0) {
                                resolutionListModel.append({
                                    "text": qsTr("Custom") + " (" + StreamingPreferences.width + "x" + StreamingPreferences.height + ")",
                                    "video_width": "" + StreamingPreferences.width,
                                    "video_height": "" + StreamingPreferences.height,
                                    "is_custom": true
                                })
                                selectedIndex = resolutionListModel.count - 1
                            } else {
                                resolutionListModel.append({"text": qsTr("Custom"), "video_width": "",
                                                            "video_height": "", "is_custom": true})
                            }
                            currentIndex = selectedIndex
                            lastIndexValue = selectedIndex
                            recalculateWidth()
                        }

                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            // Refresh display data before using it to build the list
                            SystemProperties.refreshDisplays()

                            // Add native and safe area resolutions for all attached displays
                            var done = false
                            for (var displayIndex = 0; !done; displayIndex++) {
                                var screenRect = SystemProperties.getNativeResolution(displayIndex);
                                var safeAreaRect = SystemProperties.getSafeAreaResolution(displayIndex);

                                if (screenRect.width === 0) {
                                    // Exceeded max count of displays
                                    done = true
                                    break
                                }

                                addDetectedResolution(qsTr("Native"), screenRect)
                                addDetectedResolution(qsTr("Native (Excluding Notch)"), safeAreaRect)
                            }

                            // Prune resolutions that are over the decoder's maximum
                            var max_pixels = SystemProperties.maximumResolution.width * SystemProperties.maximumResolution.height;
                            if (max_pixels > 0) {
                                for (var j = 0; j < resolutionComboBox.count; j++) {
                                    var existing_width = parseInt(resolutionListModel.get(j).video_width);
                                    var existing_height = parseInt(resolutionListModel.get(j).video_height);

                                    if (existing_width * existing_height > max_pixels) {
                                        resolutionListModel.remove(j)
                                        j--
                                    }
                                }
                            }

                            // load the saved width/height, and iterate through the ComboBox until a match is found
                            // and set it to that index.
                            var saved_width = StreamingPreferences.width
                            var saved_height = StreamingPreferences.height
                            var index_set = false
                            for (var i = 0; i < resolutionListModel.count; i++) {
                                var el_width = parseInt(resolutionListModel.get(i).video_width);
                                var el_height = parseInt(resolutionListModel.get(i).video_height);

                                if (saved_width === el_width && saved_height === el_height) {
                                    currentIndex = i
                                    index_set = true
                                    break
                                }
                            }

                            if (!index_set) {
                                // We did not find a match. This must be a custom resolution.
                                resolutionListModel.append({
                                                               "text": qsTr("Custom")+" ("+StreamingPreferences.width+"x"+StreamingPreferences.height+")",
                                                               "video_width": ""+StreamingPreferences.width,
                                                               "video_height": ""+StreamingPreferences.height,
                                                               "is_custom": true
                                                           })
                                currentIndex = resolutionListModel.count - 1
                            }
                            else {
                                resolutionListModel.append({
                                                               "text": qsTr("Custom"),
                                                               "video_width": "",
                                                               "video_height": "",
                                                               "is_custom": true
                                                           })
                            }

                            // Since we don't call activate() here, we need to trigger
                            // width calculation manually
                            recalculateWidth()

                            lastIndexValue = currentIndex
                        }

                        id: resolutionComboBox
                        maximumWidth: parent.width / 2
                        textRole: "text"
                        model: ListModel {
                            id: resolutionListModel
                            // Other elements may be added at runtime
                            // based on attached display resolution
                            ListElement {
                                text: qsTr("720p")
                                video_width: "1280"
                                video_height: "720"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("1080p")
                                video_width: "1920"
                                video_height: "1080"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("1440p")
                                video_width: "2560"
                                video_height: "1440"
                                is_custom: false
                            }
                            ListElement {
                                text: qsTr("4K")
                                video_width: "3840"
                                video_height: "2160"
                                is_custom: false
                            }
                        }

                        function updateBitrateForSelection() {
                            var selectedWidth = parseInt(resolutionListModel.get(currentIndex).video_width)
                            var selectedHeight = parseInt(resolutionListModel.get(currentIndex).video_height)

                            // Only modify the bitrate if the values actually changed
                            if (StreamingPreferences.width !== selectedWidth || StreamingPreferences.height !== selectedHeight) {
                                StreamingPreferences.width = selectedWidth
                                StreamingPreferences.height = selectedHeight

                                if (StreamingPreferences.autoAdjustBitrate) {
                                    StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                              StreamingPreferences.height,
                                                                                                              StreamingPreferences.fps,
                                                                                                              StreamingPreferences.enableYUV444,
                                                                                                              StreamingPreferences.videoCodecConfig,
                                                                                                              StreamingPreferences.enableHdr);
                                    slider.value = StreamingPreferences.bitrateKbps
                                }
                            }

                            lastIndexValue = currentIndex
                        }

                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated : {
                            if (resolutionListModel.get(currentIndex).is_custom) {
                                customResolutionDialog.open()
                            }
                            else {
                                updateBitrateForSelection()
                            }
                        }

                        NavigableDialog {
                            id: customResolutionDialog
                            standardButtons: Dialog.Ok | Dialog.Cancel
                            onOpened: {
                                // Force keyboard focus on the textbox so keyboard navigation works
                                widthField.forceActiveFocus()

                                // standardButton() was added in Qt 5.10, so we must check for it first
                                if (customResolutionDialog.standardButton) {
                                    customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                }
                            }

                            onClosed: {
                                widthField.clear()
                                heightField.clear()
                            }

                            onRejected: {
                                resolutionComboBox.currentIndex = resolutionComboBox.lastIndexValue
                            }

                            function isInputValid() {
                                // If we have text in either textbox that isn't valid,
                                // reject the input.
                                if ((!widthField.acceptableInput && widthField.text) ||
                                        (!heightField.acceptableInput && heightField.text)) {
                                    return false
                                }

                                // The textboxes need to have text or placeholder text
                                if ((!widthField.text && !widthField.placeholderText) ||
                                        (!heightField.text && !heightField.placeholderText)) {
                                    return false
                                }

                                return true
                            }

                            onAccepted: {
                                // Reject if there's invalid input
                                if (!isInputValid()) {
                                    reject()
                                    return
                                }

                                var width = widthField.text ? widthField.text : widthField.placeholderText
                                var height = heightField.text ? heightField.text : heightField.placeholderText

                                // Find and update the custom entry
                                for (var i = 0; i < resolutionListModel.count; i++) {
                                    if (resolutionListModel.get(i).is_custom) {
                                        resolutionListModel.setProperty(i, "video_width", width)
                                        resolutionListModel.setProperty(i, "video_height", height)
                                        resolutionListModel.setProperty(i, "text", "Custom ("+width+"x"+height+")")

                                        // Now update the bitrate using the custom resolution
                                        resolutionComboBox.currentIndex = i
                                        resolutionComboBox.updateBitrateForSelection()

                                        // Update the combobox width too
                                        resolutionComboBox.recalculateWidth()
                                        break
                                    }
                                }
                            }

                            ColumnLayout {
                                Label {
                                    text: qsTr("Custom resolutions are not officially supported by GeForce Experience, so it will not set your host display resolution. You will need to set it manually while in game.") + "\n\n" +
                                          qsTr("Resolutions that are not supported by your client or host PC may cause streaming errors.") + "\n"
                                    wrapMode: Label.WordWrap
                                    Layout.maximumWidth: 300
                                }

                                Label {
                                    text: qsTr("Enter a custom resolution:")
                                    font.bold: true
                                }

                                RowLayout {
                                    TextField {
                                        id: widthField
                                        maximumLength: 5
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: resolutionListModel.get(resolutionComboBox.currentIndex).video_width
                                        validator: IntValidator{bottom:256; top:8192}
                                        focus: true

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customResolutionDialog.standardButton) {
                                                customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            customResolutionDialog.accept()
                                        }

                                        Keys.onEnterPressed: {
                                            customResolutionDialog.accept()
                                        }
                                    }

                                    Label {
                                        text: "x"
                                        font.bold: true
                                    }

                                    TextField {
                                        id: heightField
                                        maximumLength: 5
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: resolutionListModel.get(resolutionComboBox.currentIndex).video_height
                                        validator: IntValidator{bottom:256; top:8192}

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customResolutionDialog.standardButton) {
                                                customResolutionDialog.standardButton(Dialog.Ok).enabled = customResolutionDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            customResolutionDialog.accept()
                                        }

                                        Keys.onEnterPressed: {
                                            customResolutionDialog.accept()
                                        }
                                    }
                                }
                            }
                        }
                    }

                    AutoResizingComboBox {
                        property int lastIndexValue

                        function updateBitrateForSelection() {
                            // Only modify the bitrate if the values actually changed
                            var selectedFps = parseInt(model.get(fpsComboBox.currentIndex).video_fps)
                            if (StreamingPreferences.fps !== selectedFps) {
                                StreamingPreferences.fps = selectedFps

                                if (StreamingPreferences.autoAdjustBitrate) {
                                    StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                              StreamingPreferences.height,
                                                                                                              StreamingPreferences.fps,
                                                                                                              StreamingPreferences.enableYUV444,
                                                                                                              StreamingPreferences.videoCodecConfig,
                                                                                                              StreamingPreferences.enableHdr);
                                    slider.value = StreamingPreferences.bitrateKbps
                                }
                            }

                            lastIndexValue = currentIndex
                        }

                        NavigableDialog {
                            function isInputValid() {
                                // If we have text that isn't valid, reject the input.
                                if (!fpsField.acceptableInput && fpsField.text) {
                                    return false
                                }

                                // The textbox needs to have text or placeholder text
                                if (!fpsField.text && !fpsField.placeholderText) {
                                    return false
                                }

                                return true
                            }

                            id: customFpsDialog
                            standardButtons: Dialog.Ok | Dialog.Cancel
                            onOpened: {
                                // Force keyboard focus on the textbox so keyboard navigation works
                                fpsField.forceActiveFocus()

                                // standardButton() was added in Qt 5.10, so we must check for it first
                                if (customFpsDialog.standardButton) {
                                    customFpsDialog.standardButton(Dialog.Ok).enabled = customFpsDialog.isInputValid()
                                }
                            }

                            onClosed: {
                                fpsField.clear()
                            }

                            onRejected: {
                                fpsComboBox.currentIndex = fpsComboBox.lastIndexValue
                            }

                            onAccepted: {
                                // Reject if there's invalid input
                                if (!isInputValid()) {
                                    reject()
                                    return
                                }

                                var fps = fpsField.text ? fpsField.text : fpsField.placeholderText

                                // Find and update the custom entry
                                for (var i = 0; i < fpsListModel.count; i++) {
                                    if (fpsListModel.get(i).is_custom) {
                                        fpsListModel.setProperty(i, "video_fps", fps)
                                        fpsListModel.setProperty(i, "text", qsTr("Custom (%1 FPS)").arg(fps))

                                        // Now update the bitrate using the custom resolution
                                        fpsComboBox.currentIndex = i
                                        fpsComboBox.updateBitrateForSelection()

                                        // Update the combobox width too
                                        fpsComboBox.recalculateWidth()
                                        break
                                    }
                                }
                            }

                            ColumnLayout {
                                Label {
                                    text: qsTr("Enter a custom frame rate:")
                                    font.bold: true
                                }

                                RowLayout {
                                    TextField {
                                        id: fpsField
                                        maximumLength: 4
                                        inputMethodHints: Qt.ImhDigitsOnly
                                        placeholderText: fpsListModel.get(fpsComboBox.currentIndex).video_fps
                                        validator: IntValidator{bottom:10; top:9999}
                                        focus: true

                                        onTextChanged: {
                                            // standardButton() was added in Qt 5.10, so we must check for it first
                                            if (customFpsDialog.standardButton) {
                                                customFpsDialog.standardButton(Dialog.Ok).enabled = customFpsDialog.isInputValid()
                                            }
                                        }

                                        Keys.onReturnPressed: {
                                            customFpsDialog.accept()
                                        }

                                        Keys.onEnterPressed: {
                                            customFpsDialog.accept()
                                        }
                                    }
                                }
                            }
                        }

                        function addRefreshRateOrdered(fpsListModel, refreshRate, description, custom, vrr) {
                            var indexToAdd = 0
                            for (var j = 0; j < fpsListModel.count; j++) {
                                var existing_fps = parseInt(fpsListModel.get(j).video_fps);

                                if (refreshRate === existing_fps || (custom && fpsListModel.get(j).is_custom)) {
                                    // Duplicate entry, skip
                                    indexToAdd = -1
                                    break
                                }
                                else if (refreshRate > existing_fps) {
                                    // Candidate entrypoint after this entry
                                    indexToAdd = j + 1
                                }
                            }

                            // Insert this frame rate if it's not a duplicate
                            if (indexToAdd >= 0) {
                                // Custom values always go at the end of the list
                                if (custom) {
                                    indexToAdd = fpsListModel.count
                                }

                                fpsListModel.insert(indexToAdd,
                                                    {
                                                        "text": description,
                                                        "video_fps": ""+refreshRate,
                                                        "is_custom": custom,
                                                        "is_vrr": vrr === true
                                                    })
                            }

                            return indexToAdd
                        }

                        function reinitialize() {
                            for (var customIndex = fpsListModel.count - 1; customIndex >= 0; customIndex--) {
                                if (fpsListModel.get(customIndex).is_custom || fpsListModel.get(customIndex).is_vrr) {
                                    fpsListModel.remove(customIndex)
                                }
                            }

                            // Add native refresh rate for all attached displays
                            var done = false
                            for (var displayIndex = 0; !done; displayIndex++) {
                                var refreshRate = SystemProperties.getRefreshRate(displayIndex);
                                if (refreshRate === 0) {
                                    // Exceeded max count of displays
                                    done = true
                                    break
                                }

                                addRefreshRateOrdered(fpsListModel, refreshRate, qsTr("%1 FPS").arg(refreshRate), false)
                            }

                            // Calculated VRR rates, a little below each refresh rate so frames
                            // stay inside the display's adaptive range. Native rates keep their
                            // plain labels when a calculated rate matches one.
                            for (var vrrIndex = 0; StreamingPreferences.enableVsync && StreamingPreferences.enableVrr; vrrIndex++) {
                                var vrrRefreshRate = SystemProperties.getRefreshRate(vrrIndex);
                                if (vrrRefreshRate === 0) {
                                    break
                                }

                                var vrrRate = StreamingPreferences.vrrRateForRefresh(vrrRefreshRate)
                                if (vrrRate > 0) {
                                    addRefreshRateOrdered(fpsListModel, vrrRate, qsTr("%1 FPS (VRR)").arg(vrrRate), false, true)
                                }
                                var lowLatencyRate = StreamingPreferences.lowLatencyVrrRateForRefresh(vrrRefreshRate)
                                if (lowLatencyRate > 0) {
                                    addRefreshRateOrdered(fpsListModel, lowLatencyRate, qsTr("%1 FPS (VRR, lower latency)").arg(lowLatencyRate), false, true)
                                }
                            }

                            var saved_fps = StreamingPreferences.fps
                            var found = false
                            for (var i = 0; i < model.count; i++) {
                                var el_fps = parseInt(model.get(i).video_fps);

                                // Look for a matching frame rate
                                if (saved_fps === el_fps) {
                                    currentIndex = i
                                    found = true
                                    break
                                }
                            }

                            // If we didn't find one, add a custom frame rate for the current value
                            if (!found) {
                                currentIndex = addRefreshRateOrdered(model, saved_fps, qsTr("Custom (%1 FPS)").arg(saved_fps), true)
                            }
                            else {
                                addRefreshRateOrdered(model, "", qsTr("Custom"), true)
                            }

                            recalculateWidth()

                            lastIndexValue = currentIndex
                        }

                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            reinitialize()
                            languageChanged.connect(reinitialize)
                        }

                        model: ListModel {
                            id: fpsListModel
                            // Other elements may be added at runtime
                            ListElement {
                                text: qsTr("30 FPS")
                                video_fps: "30"
                                is_custom: false
                                is_vrr: false
                            }
                            ListElement {
                                text: qsTr("60 FPS")
                                video_fps: "60"
                                is_custom: false
                                is_vrr: false
                            }
                        }

                        id: fpsComboBox
                        maximumWidth: parent.width / 2
                        textRole: "text"
                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated : {
                            if (model.get(currentIndex).is_custom) {
                                customFpsDialog.open()
                            }
                            else {
                                updateBitrateForSelection()
                            }
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: bitrateTitle
                    text: qsTr("Video bitrate:")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                Label {
                    width: parent.width
                    id: bitrateDesc
                    text: StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_PYROWAVE ?
                              qsTr("PyroWave is intra-only: bitrate is a per-frame quality budget and scales linearly with frame rate. High-refresh 4K needs substantially more bandwidth.") :
                              qsTr("Lower the bitrate on slower connections. Raise the bitrate to increase image quality.")
                    font.pointSize: 9
                    wrapMode: Text.Wrap
                }

                Row {
                    width: parent.width
                    spacing: 5

                    Slider {
                        id: slider

                        value: StreamingPreferences.bitrateKbps

                        stepSize: 500
                        from : 500
                        to: StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_PYROWAVE ? 2000000 : (StreamingPreferences.unlockBitrate ? 500000 : 150000)

                        snapMode: "SnapOnRelease"
                        width: Math.min(bitrateDesc.implicitWidth, parent.width - (resetBitrateButton.visible ? resetBitrateButton.width + parent.spacing : 0))

                        onValueChanged: {
                            bitrateTitle.text = qsTr("Video bitrate: %1 Mbps").arg(value / 1000.0)
                            if (!StreamingPreferences.applyingProfile) {
                                StreamingPreferences.bitrateKbps = value
                            }
                        }

                        onMoved: {
                            StreamingPreferences.autoAdjustBitrate = false
                        }

                        Component.onCompleted: {
                            // Refresh the text after translations change
                            languageChanged.connect(valueChanged)
                        }
                    }

                    Button {
                        id: resetBitrateButton
                        text: qsTr("Use Default (%1 Mbps)").arg(StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444, StreamingPreferences.videoCodecConfig, StreamingPreferences.enableHdr) / 1000.0)
                        visible: StreamingPreferences.bitrateKbps !== StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444, StreamingPreferences.videoCodecConfig, StreamingPreferences.enableHdr)
                        onClicked: {
                            var defaultBitrate = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444, StreamingPreferences.videoCodecConfig, StreamingPreferences.enableHdr)
                            StreamingPreferences.bitrateKbps = defaultBitrate
                            StreamingPreferences.autoAdjustBitrate = true
                            slider.value = defaultBitrate
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: windowModeTitle
                    text: qsTr("Display mode")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.hasDesktopEnvironment
                }

                AutoResizingComboBox {
                    function createModel() {
                        var model = Qt.createQmlObject('import QtQuick 2.0; ListModel {}', parent, '')

                        model.append({
                                         text: qsTr("Fullscreen"),
                                         val: StreamingPreferences.WM_FULLSCREEN
                                     })

                        model.append({
                                         text: qsTr("Borderless windowed"),
                                         val: StreamingPreferences.WM_FULLSCREEN_DESKTOP
                                     })

                        model.append({
                                         text: qsTr("Windowed"),
                                         val: StreamingPreferences.WM_WINDOWED
                                     })


                        // Set the recommended option based on the OS
                        for (var i = 0; i < model.count; i++) {
                            var thisWm = model.get(i).val;
                            if (thisWm === StreamingPreferences.recommendedFullScreenMode) {
                                model.get(i).text += " " + qsTr("(Recommended)")
                                model.move(i, 0, 1)
                                break
                            }
                        }

                        return model
                    }


                    // This is used on initialization and upon retranslation
                    function reinitialize() {
                        if (!visible) {
                            // Do nothing if the control won't even be visible
                            return
                        }

                        model = createModel()
                        currentIndex = 0

                        // Set the current value based on the saved preferences
                        var savedWm = StreamingPreferences.windowMode
                        for (var i = 0; i < model.count; i++) {
                             var thisWm = model.get(i).val;
                             if (savedWm === thisWm) {
                                 currentIndex = i
                                 break
                             }
                        }

                    }

                    Component.onCompleted: {
                        reinitialize()
                        languageChanged.connect(reinitialize)
                    }

                    id: windowModeComboBox
                    visible: SystemProperties.hasDesktopEnvironment
                    enabled: !SystemProperties.rendererAlwaysFullScreen
                    hoverEnabled: true
                    textRole: "text"
                    onActivated: {
                        StreamingPreferences.windowMode = model.get(currentIndex).val
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Fullscreen generally provides the best performance, but borderless windowed may work better with features like macOS Spaces, Alt+Tab, screenshot tools, on-screen overlays, etc.")
                }

                Row {
                    spacing: 5
                    width: parent.width

                    CheckBox {
                        id: vsyncCheck
                        hoverEnabled: true
                        text: qsTr("V-Sync")
                        font.pointSize:  12
                        checked: StreamingPreferences.enableVsync
                        onCheckedChanged: {
                            if (!StreamingPreferences.applyingProfile && StreamingPreferences.enableVsync !== checked) {
                                StreamingPreferences.enableVsync = checked
                                // VRR frame rate choices require V-Sync
                                fpsComboBox.reinitialize()
                            }
                        }

                        ToolTip.delay: 1000
                        ToolTip.timeout: 5000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Disabling V-Sync allows sub-frame rendering latency, but it can display visible tearing")
                    }

                    CheckBox {
                        id: framePacingCheck
                        hoverEnabled: true
                        text: qsTr("Frame pacing")
                        font.pointSize:  12
                        enabled: StreamingPreferences.enableVsync
                        checked: StreamingPreferences.enableVsync && StreamingPreferences.framePacing
                        onCheckedChanged: {
                            if (!StreamingPreferences.applyingProfile) {
                                StreamingPreferences.framePacing = checked
                            }
                        }
                        ToolTip.delay: 1000
                        ToolTip.timeout: 5000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Frame pacing reduces micro-stutter by delaying frames that come in too early")
                    }
                }

                CheckBox {
                    id: fixedRefreshCheck
                    width: parent.width
                    hoverEnabled: true
                    // Uses the Vulkan renderer's pacing worker, available on Linux
                    visible: Qt.platform.os === "linux"
                    text: qsTr("Fixed-refresh pacing")
                    font.pointSize: 12
                    enabled: StreamingPreferences.enableVsync
                    checked: StreamingPreferences.enableVsync && StreamingPreferences.fixedRefreshPacing
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile && StreamingPreferences.enableVsync) {
                            StreamingPreferences.fixedRefreshPacing = checked
                        }
                    }
                    ToolTip.delay: 1000
                    ToolTip.timeout: 10000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("When VRR is not in use, place each frame on a display refresh learned from the display's presentation feedback (for example Gamescope on a Steam Deck), presenting it as soon as it is ready instead of at a fixed delay. With Frame pacing on, one frame is kept per refresh. Uses the Vulkan renderer.")
                }

                CheckBox {
                    id: vrrCheck
                    width: parent.width
                    hoverEnabled: true
                    text: qsTr("Variable refresh rate (VRR)")
                    font.pointSize: 12
                    enabled: StreamingPreferences.enableVsync
                    checked: StreamingPreferences.enableVsync && StreamingPreferences.enableVrr
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile && StreamingPreferences.enableVsync &&
                                StreamingPreferences.enableVrr !== checked) {
                            StreamingPreferences.enableVrr = checked
                            // Offer the calculated VRR frame rates (the saved FPS is kept)
                            fpsComboBox.reinitialize()
                        }
                    }
                    ToolTip.delay: 1000
                    ToolTip.timeout: 8000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Present each frame when the host's frame timing says it is due, on a display with VRR (FreeSync, G-Sync Compatible, HDMI VRR) enabled. Frames are not held for a fixed refresh, and network and decoding jitter are smoothed with a small adaptive buffer. Requires V-Sync and a stream frame rate at or below the display's refresh rate; streams in fullscreen.")
                }

                Row {
                    spacing: 5
                    width: parent.width
                    visible: vrrCheck.checked

                    Label {
                        text: qsTr("VRR timing:")
                        font.pointSize: 12
                        anchors.verticalCenter: parent.verticalCenter
                    }

                    AutoResizingComboBox {
                        id: vrrTimingComboBox
                        textRole: "text"
                        model: ListModel {
                            ListElement { text: qsTr("Smoothest"); val: StreamingPreferences.VLM_SMOOTHEST }
                            ListElement { text: qsTr("Balanced"); val: StreamingPreferences.VLM_BALANCED }
                            ListElement { text: qsTr("Lowest latency"); val: StreamingPreferences.VLM_LOWEST_LATENCY }
                        }
                        currentIndex: StreamingPreferences.vrrLatencyMode
                        onActivated: {
                            StreamingPreferences.applyVrrPreset(model.get(currentIndex).val)
                        }
                        ToolTip.delay: 1000
                        ToolTip.timeout: 8000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Smoothest buffers up to four source frames to ride out unsteady delivery. Balanced buffers up to one frame. Lowest latency buffers at most half a frame and accepts more uneven frames.")
                    }

                    Button {
                        text: StreamingPreferences.vrrTimingCustomized ? qsTr("Customized…") : qsTr("Customize…")
                        onClicked: vrrTimingDialog.open()
                    }

                    VrrTimingSettings {
                        id: vrrTimingDialog
                    }
                }

                CheckBox {
                    width: parent.width
                    hoverEnabled: true
                    visible: vrrCheck.checked
                    text: qsTr("Reduce judder")
                    font.pointSize: 12
                    checked: StreamingPreferences.smoothVrrFrameTiming
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.smoothVrrFrameTiming = checked
                        }
                    }
                    ToolTip.delay: 1000
                    ToolTip.timeout: 8000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Evens out uneven host frame timing (for example a game alternating short and long frames) by moving frames by up to a few milliseconds. Turn off to follow the host's timestamps exactly.")
                }

                Row {
                    spacing: 5
                    width: parent.width
                    visible: Qt.platform.os === "windows"

                    Label {
                        text: qsTr("Frame generation:")
                        font.pointSize: 12
                        anchors.verticalCenter: parent.verticalCenter
                    }

                    AutoResizingComboBox {
                        id: frameGenComboBox
                        textRole: "text"
                        model: ListModel {
                            ListElement { text: qsTr("Off"); val: 1 }
                            ListElement { text: qsTr("2x"); val: 2 }
                            ListElement { text: qsTr("3x"); val: 3 }
                            ListElement { text: qsTr("4x"); val: 4 }
                        }
                        currentIndex: Math.max(0, Math.min(3, StreamingPreferences.frameGenMultiplier - 1))
                        onActivated: {
                            StreamingPreferences.frameGenMultiplier = model.get(currentIndex).val
                        }
                        ToolTip.delay: 1000
                        ToolTip.timeout: 10000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Shows generated frames between the streamed ones, using the pyrolight-lsfg plugin next to Pyrolight.exe and lsfg-vk.dll from Lossless Scaling. Uses the Vulkan renderer and adds up to one stream frame of latency. Set the display refresh rate to at least the stream frame rate times the multiplier, and keep frame pacing and VRR off.")
                    }

                    AutoResizingComboBox {
                        id: frameGenFlowComboBox
                        visible: StreamingPreferences.frameGenMultiplier > 1
                        textRole: "text"
                        model: ListModel {
                            ListElement { text: qsTr("Flow 100%"); val: 100 }
                            ListElement { text: qsTr("Flow 75%"); val: 75 }
                            ListElement { text: qsTr("Flow 50%"); val: 50 }
                            ListElement { text: qsTr("Flow 25%"); val: 25 }
                        }
                        currentIndex: {
                            var scale = StreamingPreferences.frameGenFlowScale
                            return scale >= 88 ? 0 : scale >= 63 ? 1 : scale >= 38 ? 2 : 3
                        }
                        onActivated: {
                            StreamingPreferences.frameGenFlowScale = model.get(currentIndex).val
                        }
                        ToolTip.delay: 1000
                        ToolTip.timeout: 8000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Resolution of the motion estimation. Lower values cost less GPU time; use them at 4K or on slower GPUs.")
                    }

                    CheckBox {
                        visible: StreamingPreferences.frameGenMultiplier > 1
                        hoverEnabled: true
                        text: qsTr("Performance mode")
                        font.pointSize: 12
                        checked: StreamingPreferences.frameGenPerformance
                        onCheckedChanged: {
                            if (!StreamingPreferences.applyingProfile) {
                                StreamingPreferences.frameGenPerformance = checked
                            }
                        }
                        ToolTip.delay: 1000
                        ToolTip.timeout: 8000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("Uses a lighter generation model, with lower quality, for slower GPUs.")
                    }
                }

                CheckBox {
                    id: benqGr10Check
                    // Rechecked while VRR is on, so a dock connected later appears
                    property int dockState: SystemProperties.Gr10Absent
                    width: parent.width
                    hoverEnabled: true
                    visible: vrrCheck.checked && dockState !== SystemProperties.Gr10Absent
                    text: qsTr("Restore lost VRR through a BenQ GR10 dock")
                    font.pointSize: 12
                    checked: StreamingPreferences.benqGr10VrrRestart
                    onCheckedChanged: StreamingPreferences.benqGr10VrrRestart = checked
                    ToolTip.delay: 1000
                    ToolTip.timeout: 10000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("On a Steam Deck, when a VRR-capable display connected through a BenQ GR10 dock reports no VRR support, restart the dock once before streaming. USB and Ethernet briefly disconnect. Enable only for a VRR-capable display.") +
                                  (dockState === SystemProperties.Gr10Unavailable ?
                                       "\n\n" + qsTr("Pyrolight cannot access this dock: connect it directly to the Steam Deck and give the current user permission to use its USB device.") : "")

                    Timer {
                        interval: 2000
                        repeat: true
                        triggeredOnStart: true
                        running: vrrCheck.checked
                        onTriggered: benqGr10Check.dockState = SystemProperties.benqGr10State()
                    }
                }

                CheckBox {
                    id: enableHdr
                    width: parent.width
                    text: qsTr("Enable HDR")
                    font.pointSize: 12

                    enabled: SystemProperties.supportsHdr
                    checked: enabled && StreamingPreferences.enableHdr
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile && StreamingPreferences.enableHdr !== checked) {
                            StreamingPreferences.enableHdr = checked
                            if (StreamingPreferences.autoAdjustBitrate) {
                                var defaultBitrate = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444, StreamingPreferences.videoCodecConfig, StreamingPreferences.enableHdr)
                                StreamingPreferences.bitrateKbps = defaultBitrate
                                slider.value = defaultBitrate
                            }
                        }
                    }

                    // Updating StreamingPreferences.videoCodecConfig is handled above

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: enabled ?
                                      qsTr("The stream will be HDR-capable, but some games may require an HDR monitor on your host PC to enable HDR mode.")
                                    :
                                      qsTr("HDR streaming is not supported on this PC.")
                }
            }
        }

        GroupBox {

            id: audioSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Audio Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: resAudioTitle
                    text: qsTr("Audio configuration")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        settingsPage.selectModelValue(audioComboBox, audioListModel,
                                                      StreamingPreferences.audioConfig)
                    }

                    id: audioComboBox
                    textRole: "text"
                    model: ListModel {
                        id: audioListModel
                        ListElement {
                            text: qsTr("Stereo")
                            val: StreamingPreferences.AC_STEREO
                        }
                        ListElement {
                            text: qsTr("5.1 surround sound")
                            val: StreamingPreferences.AC_51_SURROUND
                        }
                        ListElement {
                            text: qsTr("7.1 surround sound")
                            val: StreamingPreferences.AC_71_SURROUND
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.audioConfig = audioListModel.get(currentIndex).val
                    }
                }

                Label {
                    width: parent.width
                    id: audioQualityTitle
                    text: qsTr("Audio quality")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        settingsPage.selectModelValue(audioQualityComboBox, audioQualityListModel,
                                                      StreamingPreferences.audioQuality)
                    }

                    id: audioQualityComboBox
                    textRole: "text"
                    model: ListModel {
                        id: audioQualityListModel
                        ListElement {
                            text: qsTr("Host default")
                            val: StreamingPreferences.AQ_HOST_DEFAULT
                        }
                        ListElement {
                            text: qsTr("Standard")
                            val: StreamingPreferences.AQ_STANDARD
                        }
                        ListElement {
                            text: qsTr("High")
                            val: StreamingPreferences.AQ_HIGH
                        }
                        ListElement {
                            text: qsTr("Maximum")
                            val: StreamingPreferences.AQ_MAXIMUM
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.audioQuality = audioQualityListModel.get(currentIndex).val
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 8000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Pyroshine hosts stream stereo at 96 kbps (Standard), 256 kbps (High) or 512 kbps (Maximum), with higher surround bitrates. High and Maximum also request high-quality surround sound from any host. Host default uses the host's setting.")
                }


                CheckBox {
                    id: audioPcCheck
                    width: parent.width
                    text: qsTr("Mute host PC speakers while streaming")
                    font.pointSize: 12
                    checked: !StreamingPreferences.playAudioOnHost
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.playAudioOnHost = !checked
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("You must restart any game currently in progress for this setting to take effect")
                }

                CheckBox {
                    id: muteOnFocusLossCheck
                    width: parent.width
                    text: qsTr("Mute audio stream when Moonlight is not the active window")
                    font.pointSize: 12
                    visible: SystemProperties.hasDesktopEnvironment
                    checked: StreamingPreferences.muteOnFocusLoss
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.muteOnFocusLoss = checked
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Mutes Moonlight's audio when you Alt+Tab out of the stream or click on a different window.")
                }

                CheckBox {
                    id: microphoneCheck
                    width: parent.width
                    text: qsTr("Send microphone to the host")
                    font.pointSize: 12
                    checked: StreamingPreferences.enableMicrophone
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.enableMicrophone = checked
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 8000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Talk in games and chat apps on the host. The host hears it as its streaming microphone; hosts that offer it include Pyroshine, Rubylight and Apollo. Mute and unmute while streaming with Ctrl+Alt+Shift+U.")
                }

                Label {
                    width: parent.width
                    id: micEchoTitle
                    text: qsTr("Microphone echo cancellation")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: StreamingPreferences.enableMicrophone
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        settingsPage.selectModelValue(micEchoComboBox, micEchoListModel,
                                                      StreamingPreferences.micEchoCancel)
                    }

                    id: micEchoComboBox
                    visible: StreamingPreferences.enableMicrophone
                    textRole: "text"
                    model: ListModel {
                        id: micEchoListModel
                        ListElement {
                            text: qsTr("Automatic")
                            val: StreamingPreferences.MEC_AUTO
                        }
                        ListElement {
                            text: qsTr("On")
                            val: StreamingPreferences.MEC_ON
                        }
                        ListElement {
                            text: qsTr("Off")
                            val: StreamingPreferences.MEC_OFF
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.micEchoCancel = micEchoListModel.get(currentIndex).val
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 8000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Keeps the host's own sound, played from your speakers, out of the microphone. Automatic and On record from the system's echo-cancelled microphone when there is one (on Linux, PipeWire's or PulseAudio's echo-cancel module). Off sends the default microphone as it is, which suits headphones.")
                }
            }
        }

        GroupBox {
            id: hostSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Host Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: optimizeGameSettingsCheck
                    width: parent.width
                    text: qsTr("Optimize game settings for streaming")
                    font.pointSize:  12
                    checked: StreamingPreferences.gameOptimizations
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.gameOptimizations = checked
                        }
                    }
                }

                CheckBox {
                    id: quitAppAfter
                    width: parent.width
                    text: qsTr("Quit app on host PC after ending stream")
                    font.pointSize: 12
                    checked: StreamingPreferences.quitAppAfter
                    onCheckedChanged: {
                        StreamingPreferences.quitAppAfter = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This will close the app or game you are streaming when you end your stream. You will lose any unsaved progress!")
                }
            }
        }

        GroupBox {
            id: uiSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("UI Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: languageTitle
                    text: qsTr("Language")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        var saved_language = StreamingPreferences.language
                        currentIndex = 0
                        for (var i = 0; i < languageListModel.count; i++) {
                            var el_language = languageListModel.get(i).val;
                            if (saved_language === el_language) {
                                currentIndex = i
                                break
                            }
                        }

                        activated(currentIndex)
                    }

                    id: languageComboBox
                    textRole: "text"
                    model: ListModel {
                        id: languageListModel
                        ListElement {
                            text: qsTr("Automatic")
                            val: StreamingPreferences.LANG_AUTO
                        }
                        ListElement {
                            text: "Deutsch" // German
                            val: StreamingPreferences.LANG_DE
                        }
                        ListElement {
                            text: "English"
                            val: StreamingPreferences.LANG_EN
                        }
                        ListElement {
                            text: "Français" // French
                            val: StreamingPreferences.LANG_FR
                        }
                        ListElement {
                            text: "简体中文" // Simplified Chinese
                            val: StreamingPreferences.LANG_ZH_CN
                        }
                        ListElement {
                            text: "Norwegian Bokmål"
                            val: StreamingPreferences.LANG_NB_NO
                        }
                        ListElement {
                            text: "русский" // Russian
                            val: StreamingPreferences.LANG_RU
                        }
                        ListElement {
                            text: "Español" // Spanish
                            val: StreamingPreferences.LANG_ES
                        }
                        ListElement {
                            text: "日本語" // Japanese
                            val: StreamingPreferences.LANG_JA
                        }
                        ListElement {
                            text: "Tiếng Việt" // Vietnamese
                            val: StreamingPreferences.LANG_VI
                        }
                        ListElement {
                            text: "ภาษาไทย" // Thai
                            val: StreamingPreferences.LANG_TH
                        }
                        ListElement {
                            text: "한국어" // Korean
                            val: StreamingPreferences.LANG_KO
                        }
                        ListElement {
                            text: "Magyar" // Hungarian
                            val: StreamingPreferences.LANG_HU
                        }
                        ListElement {
                            text: "Nederlands" // Dutch
                            val: StreamingPreferences.LANG_NL
                        }
                        ListElement {
                            text: "Svenska" // Swedish
                            val: StreamingPreferences.LANG_SV
                        }
                        ListElement {
                            text: "Türkçe" // Turkish
                            val: StreamingPreferences.LANG_TR
                        }
                        /* ListElement {
                            text: "Українська" // Ukrainian
                            val: StreamingPreferences.LANG_UK
                        } */
                        ListElement {
                            text: "繁體中文" // Traditional Chinese
                            val: StreamingPreferences.LANG_ZH_TW
                        }
                        ListElement {
                            text: "Português" // Portuguese
                            val: StreamingPreferences.LANG_PT
                        }
                        ListElement {
                            text: "Português do Brasil" // Brazilian Portuguese
                            val: StreamingPreferences.LANG_PT_BR
                        }
                        ListElement {
                            text: "Ελληνικά" // Greek
                            val: StreamingPreferences.LANG_EL
                        }
                        ListElement {
                            text: "Italiano" // Italian
                            val: StreamingPreferences.LANG_IT
                        }
                        /* ListElement {
                            text: "हिन्दी, हिंदी" // Hindi
                            val: StreamingPreferences.LANG_HI
                        } */
                        ListElement {
                            text: "Język polski" // Polish
                            val: StreamingPreferences.LANG_PL
                        }
                        ListElement {
                            text: "Čeština" // Czech
                            val: StreamingPreferences.LANG_CS
                        }
                        /* ListElement {
                            text: "עִבְרִית" // Hebrew
                            val: StreamingPreferences.LANG_HE
                        } */
                        /* ListElement {
                            text: "کرمانجیی خواروو" // Central Kurdish
                            val: StreamingPreferences.LANG_CKB
                        } */
                        /* ListElement {
                            text: "Lietuvių kalba" // Lithuanian
                            val: StreamingPreferences.LANG_LT
                        } */
                        /* ListElement {
                            text: "Eesti" // Estonian
                            val: StreamingPreferences.LANG_ET
                        } */
                        ListElement {
                            text: "Български" // Bulgarian
                            val: StreamingPreferences.LANG_BG
                        }
                        /* ListElement {
                            text: "Esperanto"
                            val: StreamingPreferences.LANG_EO
                        } */
                        ListElement {
                            text: "தமிழ்" // Tamil
                            val: StreamingPreferences.LANG_TA
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        // Retranslating is expensive, so only do it if the language actually changed
                        var new_language = languageListModel.get(currentIndex).val
                        if (StreamingPreferences.language !== new_language) {
                            StreamingPreferences.language = languageListModel.get(currentIndex).val
                            if (!StreamingPreferences.retranslate()) {
                                ToolTip.show(qsTr("You must restart Moonlight for this change to take effect"), 5000)
                            }
                            else {
                                // Force the back operation to pop any AppView pages that exist.
                                // The AppView stops working after retranslate() for some reason.
                                window.clearOnBack = true

                                // Signal other controls to adjust their text
                                languageChanged()
                            }
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: uiDisplayModeTitle
                    text: qsTr("GUI display mode")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.hasDesktopEnvironment
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        if (!visible) {
                            // Do nothing if the control won't even be visible
                            return
                        }

                        var saved_uidisplaymode = StreamingPreferences.uiDisplayMode
                        currentIndex = 0
                        for (var i = 0; i < uiDisplayModeListModel.count; i++) {
                            var el_uidisplaymode = uiDisplayModeListModel.get(i).val;
                            if (saved_uidisplaymode === el_uidisplaymode) {
                                currentIndex = i
                                break
                            }
                        }

                        activated(currentIndex)
                    }

                    id: uiDisplayModeComboBox
                    visible: SystemProperties.hasDesktopEnvironment
                    textRole: "text"
                    model: ListModel {
                        id: uiDisplayModeListModel
                        ListElement {
                            text: qsTr("Windowed")
                            val: StreamingPreferences.UI_WINDOWED
                        }
                        ListElement {
                            text: qsTr("Maximized")
                            val: StreamingPreferences.UI_MAXIMIZED
                        }   
                        ListElement {
                            text: qsTr("Fullscreen")
                            val: StreamingPreferences.UI_FULLSCREEN
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.uiDisplayMode = uiDisplayModeListModel.get(currentIndex).val
                    }
                }

                CheckBox {
                    id: connectionWarningsCheck
                    width: parent.width
                    text: qsTr("Show connection quality warnings")
                    font.pointSize: 12
                    checked: StreamingPreferences.connectionWarnings
                    onCheckedChanged: {
                        StreamingPreferences.connectionWarnings = checked
                    }
                }

                CheckBox {
                    id: configurationWarningsCheck
                    width: parent.width
                    text: qsTr("Show configuration warnings")
                    font.pointSize: 12
                    checked: StreamingPreferences.configurationWarnings
                    onCheckedChanged: {
                        StreamingPreferences.configurationWarnings = checked
                    }
                }

                CheckBox {
                    visible: SystemProperties.hasDiscordIntegration
                    id: discordPresenceCheck
                    width: parent.width
                    text: qsTr("Discord Rich Presence integration")
                    font.pointSize: 12
                    checked: StreamingPreferences.richPresence
                    onCheckedChanged: {
                        StreamingPreferences.richPresence = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Updates your Discord status to display the name of the game you're streaming.")
                }

                CheckBox {
                    id: keepAwakeCheck
                    width: parent.width
                    text: qsTr("Keep the display awake while streaming")
                    font.pointSize: 12
                    checked: StreamingPreferences.keepAwake
                    onCheckedChanged: {
                        StreamingPreferences.keepAwake = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Prevents the screensaver from starting or the display from going to sleep while streaming.")
                }
            }
        }
    }

    Column {
        padding: 10
        rightPadding: 20
        anchors.left: settingsColumn1.right
        id: settingsColumn2
        width: settingsPage.width / 2
        spacing: 15

        GroupBox {
            id: inputSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Input Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: absoluteMouseCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Optimize mouse for remote desktop instead of games")
                    font.pointSize:  12
                    checked: StreamingPreferences.absoluteMouseMode
                    onCheckedChanged: {
                        StreamingPreferences.absoluteMouseMode = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 10000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This enables seamless mouse control without capturing the client's mouse cursor. It is ideal for remote desktop usage but will not work in most games.") + " " +
                                  qsTr("You can toggle this while streaming using Ctrl+Alt+Shift+M.") + "\n\n" +
                                  qsTr("NOTE: Due to a bug in GeForce Experience, this option may not work properly if your host PC has multiple monitors.")
                }

                Row {
                    spacing: 5
                    width: parent.width

                    CheckBox {
                        id: captureSysKeysCheck
                        hoverEnabled: true
                        text: qsTr("Capture system keyboard shortcuts")
                        font.pointSize: 12
                        enabled: SystemProperties.hasDesktopEnvironment
                        checked: StreamingPreferences.captureSysKeysMode !== StreamingPreferences.CSK_OFF || !SystemProperties.hasDesktopEnvironment

                        ToolTip.delay: 1000
                        ToolTip.timeout: 10000
                        ToolTip.visible: hovered
                        ToolTip.text: qsTr("This enables the capture of system-wide keyboard shortcuts like Alt+Tab that would normally be handled by the client OS while streaming.") + "\n\n" +
                                      qsTr("NOTE: Certain keyboard shortcuts like Ctrl+Alt+Del on Windows cannot be intercepted by any application, including Moonlight.")
                    }

                    AutoResizingComboBox {
                        // ignore setting the index at first, and actually set it when the component is loaded
                        Component.onCompleted: {
                            if (!visible) {
                                // Do nothing if the control won't even be visible
                                return
                            }

                            var saved_syskeysmode = StreamingPreferences.captureSysKeysMode
                            currentIndex = 0
                            for (var i = 0; i < captureSysKeysModeListModel.count; i++) {
                                var el_syskeysmode = captureSysKeysModeListModel.get(i).val;
                                if (saved_syskeysmode === el_syskeysmode) {
                                    currentIndex = i
                                    break
                                }
                            }

                            activated(currentIndex)
                        }

                        enabled: captureSysKeysCheck.checked && captureSysKeysCheck.enabled
                        textRole: "text"
                        model: ListModel {
                            id: captureSysKeysModeListModel
                            ListElement {
                                text: qsTr("in fullscreen")
                                val: StreamingPreferences.CSK_FULLSCREEN
                            }
                            ListElement {
                                text: qsTr("always")
                                val: StreamingPreferences.CSK_ALWAYS
                            }
                        }

                        function updatePref() {
                            if (!enabled) {
                                StreamingPreferences.captureSysKeysMode = StreamingPreferences.CSK_OFF
                            }
                            else {
                                StreamingPreferences.captureSysKeysMode = captureSysKeysModeListModel.get(currentIndex).val
                            }
                        }

                        // ::onActivated must be used, as it only listens for when the index is changed by a human
                        onActivated: {
                            updatePref()
                        }

                        // This handles transition of the checkbox state
                        onEnabledChanged: {
                            updatePref()
                        }
                    }
                }

                CheckBox {
                    id: absoluteTouchCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Use touchscreen as a virtual trackpad")
                    font.pointSize:  12
                    checked: !StreamingPreferences.absoluteTouchMode
                    onCheckedChanged: {
                        StreamingPreferences.absoluteTouchMode = !checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("When checked, the touchscreen acts like a trackpad. When unchecked, the touchscreen will directly control the mouse pointer.")
                }

                CheckBox {
                    id: swapMouseButtonsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Swap left and right mouse buttons")
                    font.pointSize:  12
                    checked: StreamingPreferences.swapMouseButtons
                    onCheckedChanged: {
                        StreamingPreferences.swapMouseButtons = checked
                    }
                }

                CheckBox {
                    id: reverseScrollButtonsCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Reverse mouse scrolling direction")
                    font.pointSize: 12
                    checked: StreamingPreferences.reverseScrollDirection
                    onCheckedChanged: {
                        StreamingPreferences.reverseScrollDirection = checked
                    }
                }
            }
        }

        GroupBox {
            id: gamepadSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Gamepad Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                CheckBox {
                    id: swapFaceButtonsCheck
                    width: parent.width
                    text: qsTr("Swap A/B and X/Y gamepad buttons")
                    font.pointSize: 12
                    checked: StreamingPreferences.swapFaceButtons
                    onCheckedChanged: {
                        StreamingPreferences.swapFaceButtons = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This switches gamepads into a Nintendo-style button layout")
                }

                CheckBox {
                    id: singleControllerCheck
                    width: parent.width
                    text: qsTr("Force gamepad #1 always connected")
                    font.pointSize:  12
                    checked: !StreamingPreferences.multiController
                    onCheckedChanged: {
                        StreamingPreferences.multiController = !checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Forces a single gamepad to always stay connected to the host, even if no gamepads are actually connected to this PC.") + " " +
                                  qsTr("Only enable this option when streaming a game that doesn't support gamepads being connected after startup.")
                }

                CheckBox {
                    id: gamepadMouseCheck
                    hoverEnabled: true
                    width: parent.width
                    text: qsTr("Enable mouse control with gamepads by holding the 'Start' button")
                    font.pointSize: 12
                    checked: StreamingPreferences.gamepadMouse
                    onCheckedChanged: {
                        StreamingPreferences.gamepadMouse = checked
                    }
                }

                CheckBox {
                    id: backgroundGamepadCheck
                    width: parent.width
                    text: qsTr("Process gamepad input when Moonlight is in the background")
                    font.pointSize: 12
                    visible: SystemProperties.hasDesktopEnvironment
                    checked: StreamingPreferences.backgroundGamepad
                    onCheckedChanged: {
                        StreamingPreferences.backgroundGamepad = checked
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Allows Moonlight to capture gamepad inputs even if it's not the current window in focus")
                }
            }
        }

        GroupBox {
            id: advancedSettingsGroupBox
            width: (parent.width - (parent.leftPadding + parent.rightPadding))
            padding: 12
            title: "<font color=\"" + Material.accent + "\">" + qsTr("Advanced Settings") + "</font>"
            font.pointSize: 12

            Column {
                anchors.fill: parent
                spacing: 5

                Label {
                    width: parent.width
                    id: resVDSTitle
                    text: qsTr("Video decoder")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        settingsPage.selectModelValue(decoderComboBox, decoderListModel,
                                                      StreamingPreferences.videoDecoderSelection)
                    }

                    id: decoderComboBox
                    textRole: "text"
                    model: ListModel {
                        id: decoderListModel
                        ListElement {
                            text: qsTr("Automatic (Recommended)")
                            val: StreamingPreferences.VDS_AUTO
                        }
                        ListElement {
                            text: qsTr("Force software decoding")
                            val: StreamingPreferences.VDS_FORCE_SOFTWARE
                        }
                        ListElement {
                            text: qsTr("Force hardware decoding")
                            val: StreamingPreferences.VDS_FORCE_HARDWARE
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated: {
                        if (enabled) {
                            StreamingPreferences.videoDecoderSelection = decoderListModel.get(currentIndex).val
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: resVCCTitle
                    text: qsTr("Video codec")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        if ((StreamingPreferences.isPyroWaveAvailable() ||
                                StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_PYROWAVE) &&
                                codecListModel.count === 4) {
                            codecListModel.append({text: "PyroWave", val: StreamingPreferences.VCC_FORCE_PYROWAVE})
                        }
                        settingsPage.selectModelValue(codecComboBox, codecListModel,
                                                      StreamingPreferences.videoCodecConfig)
                    }

                    id: codecComboBox
                    textRole: "text"
                    model: ListModel {
                        id: codecListModel
                        ListElement {
                            text: qsTr("Automatic (Recommended)")
                            val: StreamingPreferences.VCC_AUTO
                        }
                        ListElement {
                            text: qsTr("H.264")
                            val: StreamingPreferences.VCC_FORCE_H264
                        }
                        ListElement {
                            text: qsTr("HEVC (H.265)")
                            val: StreamingPreferences.VCC_FORCE_HEVC
                        }
                        ListElement {
                            text: qsTr("AV1")
                            val: StreamingPreferences.VCC_FORCE_AV1
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        if (enabled) {
                            StreamingPreferences.videoCodecConfig = codecListModel.get(currentIndex).val
                            if (StreamingPreferences.autoAdjustBitrate) {
                                var defaultBitrate = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width, StreamingPreferences.height, StreamingPreferences.fps, StreamingPreferences.enableYUV444, StreamingPreferences.videoCodecConfig, StreamingPreferences.enableHdr)
                                StreamingPreferences.bitrateKbps = defaultBitrate
                                slider.value = defaultBitrate
                            }
                        }
                    }
                }

                Column {
                    width: parent.width
                    spacing: 8
                    visible: StreamingPreferences.videoCodecConfig === StreamingPreferences.VCC_FORCE_PYROWAVE
                    onVisibleChanged: if (visible) networkBuffers.refresh()
                    Label {
                        width: parent.width
                        visible: text.length > 0
                        text: networkBuffers.problemText
                        color: networkBuffers.needsFix ? "orange" : palette.text
                        wrapMode: Text.Wrap
                    }
                    Label {
                        width: parent.width
                        visible: networkBuffers.needsFix
                        text: networkBuffers.fixDescription + "\n" + networkBuffers.manualHint
                        wrapMode: Text.Wrap
                    }
                    Row {
                        spacing: 8
                        visible: networkBuffers.needsFix
                        Button { text: qsTr("Fix it"); enabled: networkBuffers.canApply && !networkBuffers.busy; onClicked: networkBuffers.apply() }
                        Button { text: qsTr("Copy command"); onClicked: networkBuffers.copyCommand() }
                        Button { text: qsTr("Recheck"); enabled: !networkBuffers.busy; onClicked: networkBuffers.refresh() }
                    }
                    Label { width: parent.width; text: networkBuffers.message; visible: text.length > 0; wrapMode: Text.Wrap }
                }

                // Bandwidth calibration works for every codec on Pyroshine hosts
                // (UDP); older PyroWave hosts fall back to the HTTPS probe.
                Column {
                    width: parent.width
                    spacing: 8
                    Label {
                        width: parent.width
                        text: qsTr("Measure how much video the network to a host carries without loss. The test uses this profile's frame rate, packet size and codec, and never changes your bitrate unless you apply the result.")
                        wrapMode: Text.Wrap
                    }
                    AutoResizingComboBox {
                        id: calibrationHost
                        width: parent.width
                        textRole: "name"
                        model: []
                        onVisibleChanged: if (visible) model = networkCalibration.hosts(ComputerManager)
                        Component.onCompleted: model = networkCalibration.hosts(ComputerManager)
                        onPressedChanged: if (pressed) model = networkCalibration.hosts(ComputerManager)
                        onCurrentIndexChanged: networkBuffers.setHost(currentIndex >= 0 && model[currentIndex] ? model[currentIndex].address : "")
                        onModelChanged: networkBuffers.setHost(currentIndex >= 0 && model[currentIndex] ? model[currentIndex].address : "")
                    }
                    Button {
                        text: networkCalibration.running ? qsTr("Stop calibration") : qsTr("Calibrate network bandwidth")
                        onClicked: {
                            if (networkCalibration.running) networkCalibration.cancel()
                            else if (calibrationHost.currentIndex >= 0) networkCalibration.start(ComputerManager, calibrationHost.model[calibrationHost.currentIndex].uuid)
                        }
                    }
                    Label { width: parent.width; text: networkCalibration.message; wrapMode: Text.Wrap }
                    Button {
                        text: qsTr("Use recommended bitrate")
                        enabled: networkCalibration.ceilingKbps > 0 && !networkCalibration.running
                        onClicked: {
                            StreamingPreferences.autoAdjustBitrate = false
                            StreamingPreferences.unlockBitrate = true
                            StreamingPreferences.bitrateKbps = networkCalibration.ceilingKbps
                            slider.value = networkCalibration.ceilingKbps
                        }
                    }
                }

                Label {
                    width: parent.width
                    id: rendererTitle
                    text: qsTr("Renderer")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.isDarwin
                }

                AutoResizingComboBox {
                    // ignore setting the index at first, and actually set it when the component is loaded
                    Component.onCompleted: {
                        settingsPage.selectModelValue(rendererComboBox, rendererListModel,
                                                      StreamingPreferences.rendererSelection)
                    }

                    id: rendererComboBox
                    visible: SystemProperties.isDarwin
                    textRole: "text"
                    model: ListModel {
                        id: rendererListModel
                        ListElement {
                            text: qsTr("Automatic (Recommended)")
                            val: StreamingPreferences.RS_AUTO
                        }
                        ListElement {
                            text: "Vulkan"
                            val: StreamingPreferences.RS_VULKAN
                        }
                        ListElement {
                            text: "Metal"
                            val: StreamingPreferences.RS_METAL
                        }
                        ListElement {
                            text: "AVSampleBufferDisplayLayer"
                            val: StreamingPreferences.RS_AVSBDL
                        }
                    }
                    // ::onActivated must be used, as it only listens for when the index is changed by a human
                    onActivated : {
                        StreamingPreferences.rendererSelection = rendererListModel.get(currentIndex).val
                    }
                }

                CheckBox {
                    id: enableYUV444
                    width: parent.width
                    text: qsTr("Enable YUV 4:4:4")
                    font.pointSize: 12

                    checked: StreamingPreferences.enableYUV444
                    onCheckedChanged: {
                        // This is called on init, so only reset to default bitrate when checked state changes.
                        if (!StreamingPreferences.applyingProfile && StreamingPreferences.enableYUV444 != checked) {
                            StreamingPreferences.enableYUV444 = checked
                            if (StreamingPreferences.autoAdjustBitrate) {
                                StreamingPreferences.bitrateKbps = StreamingPreferences.getDefaultBitrate(StreamingPreferences.width,
                                                                                                          StreamingPreferences.height,
                                                                                                          StreamingPreferences.fps,
                                                                                                          StreamingPreferences.enableYUV444,
                                                                                                          StreamingPreferences.videoCodecConfig,
                                                                                                          StreamingPreferences.enableHdr);
                                slider.value = StreamingPreferences.bitrateKbps
                            }
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: enabled ?
                                      qsTr("Good for streaming desktop and text-heavy games, but not recommended for fast-paced games.")
                                    :
                                      qsTr("YUV 4:4:4 is not supported on this PC.")
                }

                CheckBox {
                    id: unlockBitrate
                    width: parent.width
                    text: qsTr("Unlock bitrate limit (Experimental)")
                    font.pointSize: 12

                    checked: StreamingPreferences.unlockBitrate
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.unlockBitrate = checked
                            StreamingPreferences.bitrateKbps = Math.min(StreamingPreferences.bitrateKbps, slider.to)
                            slider.value = StreamingPreferences.bitrateKbps
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("This unlocks extremely high video bitrates for use with Sunshine hosts. It should only be used when streaming over an Ethernet LAN connection.")
                }

                CheckBox {
                    id: enableMdns
                    width: parent.width
                    text: qsTr("Automatically find PCs on the local network (Recommended)")
                    font.pointSize: 12
                    checked: StreamingPreferences.enableMdns
                    onCheckedChanged: {
                        // This is called on init, so only do the work if we've
                        // actually changed the value.
                        if (StreamingPreferences.enableMdns != checked) {
                            StreamingPreferences.enableMdns = checked

                            // Restart polling so the mDNS change takes effect
                            if (window.pollingActive) {
                                ComputerManager.stopPollingAsync()
                                ComputerManager.startPolling()
                            }
                        }
                    }
                }

                CheckBox {
                    id: detectNetworkBlocking
                    width: parent.width
                    text: qsTr("Automatically detect blocked connections (Recommended)")
                    font.pointSize: 12
                    checked: StreamingPreferences.detectNetworkBlocking
                    onCheckedChanged: {
                        StreamingPreferences.detectNetworkBlocking = checked
                    }
                }

                CheckBox {
                    id: showPerformanceOverlay
                    width: parent.width
                    text: qsTr("Show performance stats while streaming")
                    font.pointSize: 12
                    checked: StreamingPreferences.showPerformanceOverlay
                    onCheckedChanged: {
                        if (!StreamingPreferences.applyingProfile) {
                            StreamingPreferences.showPerformanceOverlay = checked
                        }
                    }

                    ToolTip.delay: 1000
                    ToolTip.timeout: 5000
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Display real-time stream performance information while streaming.") + "\n\n" +
                                  qsTr("You can toggle it at any time while streaming using Ctrl+Alt+Shift+S or Select+L1+R1+X.") + "\n\n" +
                                  qsTr("The performance overlay is not supported on Steam Link or Raspberry Pi.")
                }

                // Read-only diagnostic of the window system Pyrolight is using (Linux only)
                Label {
                    width: parent.width
                    id: displayBackendTitle
                    text: qsTr("Display backend")
                    font.pointSize: 12
                    wrapMode: Text.Wrap
                    visible: SystemProperties.displayBackend !== ""
                }

                Label {
                    width: parent.width
                    id: displayBackendValue
                    text: SystemProperties.displayBackend
                    font.pointSize: 9
                    wrapMode: Text.Wrap
                    visible: SystemProperties.displayBackend !== ""
                }
            }
        }
    }
}
