#include "bau_systemB.h"
#include "bits.h"
#include <string.h>
#include <stdio.h>

enum NmReadSerialNumberType
{
    NM_Read_SerialNumber_By_ProgrammingMode = 0x01,
    NM_Read_SerialNumber_By_ExFactoryState = 0x02,
    NM_Read_SerialNumber_By_PowerReset = 0x03,
    NM_Read_SerialNumber_By_ManufacturerSpecific = 0xFE,
};

static constexpr auto kFunctionPropertyResultBufferMaxSize = 0xFF;
// Process Time of the A_Restart_Response, in seconds. The client takes it as the
// time-out after which communication following a master reset counts as failed
// (03_05_02 p.89), and the server shall fill it in when the restart takes longer
// than 5 s (p.81). Measured on an ESP32-C3 over Wi-Fi: the tunnel answers again
// 6.0 to 6.1 s after the A_Restart; Ethernet, ESP32-C6 and TULX32 are not
// measured. Upstream 2862750 uses 20 s for IP builds (measured there 8.0 to 9.8 s).
static constexpr uint16_t kRestartProcessTime = 20;
// Time between accepting an A_Restart and restarting, so that the T_ACK of the request
// and, on a master reset, the A_Restart_Response leave first (upstream 278d991).
static constexpr uint32_t kRestartDeferMs = 500;

BauSystemB::BauSystemB(Platform& platform): _memory(platform, _deviceObj),
     _appProgram(_memory),
    _platform(platform)
{
    _memory.addSaveRestore(&_appProgram);
}

void BauSystemB::readMemory()
{
    _memory.readMemory();
}

void BauSystemB::writeMemory()
{
    _memory.writeMemory();
}

Platform& BauSystemB::platform()
{
    return _platform;
}

ApplicationProgramObject& BauSystemB::parameters()
{
    return _appProgram;
}

DeviceObject& BauSystemB::deviceObject()
{
    return _deviceObj;
}

uint8_t BauSystemB::checkmasterResetValidity(EraseCode eraseCode, uint8_t channel)
{
    static constexpr uint8_t successCode = 0x00;          // 03_05_02 Table 5: "No Error"
    static constexpr uint8_t invalidEraseCode = 0x02;     // "Unsupported Erase Code"
    static constexpr uint8_t invalidChannelNumber = 0x03; // "Invalid Channel Number"

    // Only the confirmed restart is carried out. Without USE_DATASECURE no interface
    // object in this stack resets anything for the other erase codes (masterReset()
    // is empty or only prints), so answering them with 00h told the tool that the
    // individual address, tables or parameters had been reset while they stayed.
    // With USE_DATASECURE, SecurityInterfaceObject::masterReset() does restore the
    // FDSK as tool key on a factory reset; such a build has to accept 02h again,
    // with the reset carried out only after the response has left (upstream
    // 2862750). 03_05_02 p.88 (3): an erase code the server does not support is
    // answered with 02h; of the erase codes only the confirmed restart is mandatory
    // (AN165 3.3, draft). Upstream 82c97f9 implements the resets instead.
    if (eraseCode != EraseCode::ConfirmedRestart)
    {
        print("Unsupported erase code: ");
        println(eraseCode, HEX);
        return invalidEraseCode;
    }

    // 03_05_02 Table 4: the channel number of a confirmed restart is fixed to 00h;
    // p.88 (4) answers another one with 03h, checked after the erase code.
    // (upstream bccd064)
    if (channel != 0)
    {
        print("Invalid channel number: ");
        println(channel, HEX);
        return invalidChannelNumber;
    }

    println("Confirmed restart requested.");
    return successCode;
}

void BauSystemB::deviceDescriptorReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t descriptorType)
{
    if (descriptorType != 0)
        descriptorType = 0x3f;
    
    uint8_t data[2];
    pushWord(_deviceObj.maskVersion(), data);
    applicationLayer().deviceDescriptorReadResponse(AckRequested, priority, hopType, asap, secCtrl, descriptorType, data);
}
void BauSystemB::memoryRouterWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number,
                                             uint16_t memoryAddress, uint8_t *data)
{
    print("Writing memory at: ");
    print(memoryAddress, HEX);
    print(" length: ");
    print(number);
    print(" data: ");
    printHex("=>", data, number);
    _memory.writeMemory(memoryAddress, number, data);
    if (_deviceObj.verifyMode())
    {
        print("Sending Read indication");
        memoryRouterReadIndication(priority, hopType, asap, secCtrl, number, memoryAddress, data);
    }
}

void BauSystemB::memoryRouterReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number,
                                            uint16_t memoryAddress, uint8_t *data)
{
    applicationLayer().memoryRouterReadResponse(AckRequested, priority, hopType, asap, secCtrl, number, memoryAddress, data);
}

void BauSystemB::memoryRoutingTableReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint16_t memoryAddress, uint8_t *data)
{
    applicationLayer().memoryRoutingTableReadResponse(AckRequested, priority, hopType, asap, secCtrl, number, memoryAddress, data);
}
void BauSystemB::memoryRoutingTableReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint16_t memoryAddress)
{
    uint8_t* p = _memory.toAbsoluteChecked(memoryAddress, number);
    // OOB read guard: keep the response within NVM. A count above 250 does not fit
    // one response frame; answer it without data rather than truncated.
    if (p == nullptr || number > 250) number = 0;
    memoryRoutingTableReadIndication(priority, hopType, asap, secCtrl, number, memoryAddress, p);
}

void BauSystemB::memoryRoutingTableWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint16_t memoryAddress, uint8_t *data)
{
    print("Writing memory at: ");
    print(memoryAddress, HEX);
    print(" length: ");
    print(number);
    print(" data: ");
    printHex("=>", data, number);
    _memory.writeMemory(memoryAddress, number, data);
    if (_deviceObj.verifyMode())
        memoryRoutingTableReadIndication(priority, hopType, asap, secCtrl, number, memoryAddress, data);
}

void BauSystemB::memoryWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number,
    uint16_t memoryAddress, uint8_t * data)
{
    _memory.writeMemory(memoryAddress, number, data);
    if (_deviceObj.verifyMode())
        memoryReadIndication(priority, hopType, asap, secCtrl, number, memoryAddress, data);
}

void BauSystemB::memoryReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number,
    uint16_t memoryAddress, uint8_t * data)
{
    applicationLayer().memoryReadResponse(AckRequested, priority, hopType, asap, secCtrl, number, memoryAddress, data);
}

void BauSystemB::memoryReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number,
    uint16_t memoryAddress)
{
    uint8_t* p = _memory.toAbsoluteChecked(memoryAddress, number);
    if (p == nullptr) number = 0; // OOB read guard: keep the response within NVM
    applicationLayer().memoryReadResponse(AckRequested, priority, hopType, asap, secCtrl, number, memoryAddress, p);
}

void BauSystemB::memoryExtWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint32_t memoryAddress, uint8_t * data)
{
    _memory.writeMemory(memoryAddress, number, data);

    applicationLayer().memoryExtWriteResponse(AckRequested, priority, hopType, asap, secCtrl, ReturnCodes::Success, number, memoryAddress, _memory.toAbsolute(memoryAddress));
}

void BauSystemB::memoryExtReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint32_t memoryAddress)
{
    uint8_t* p = _memory.toAbsoluteChecked(memoryAddress, number);
    ReturnCodes code = (p != nullptr) ? ReturnCodes::Success : ReturnCodes::AddressVoid; // OOB read -> AddressVoid, no data
    if (p == nullptr) number = 0;
    applicationLayer().memoryExtReadResponse(AckRequested, priority, hopType, asap, secCtrl, code, number, memoryAddress, p);
}

void BauSystemB::doMasterReset(EraseCode eraseCode, uint8_t channel)
{
    _deviceObj.masterReset(eraseCode, channel);
    _appProgram.masterReset(eraseCode, channel);
}

void BauSystemB::restartRequestIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, RestartType restartType, EraseCode eraseCode, uint8_t channel)
{
    if (restartType == RestartType::BasicRestart)
    {
        println("Basic restart requested");
        if (_beforeRestart != 0)
            _beforeRestart();
    }
    else if (restartType == RestartType::MasterReset)
    {
        uint8_t errorCode = checkmasterResetValidity(eraseCode, channel);
        // We send the restart response now before actually applying the reset values;
        // the Process Time tells the client how long the restart takes (kRestartProcessTime).
        applicationLayer().restartResponse(AckRequested, priority, hopType, secCtrl, errorCode, (errorCode == 0) ? kRestartProcessTime : 0, asap);

        // A refused master reset (02h unsupported erase code, 03h invalid channel
        // number) is not carried out and no restart follows: 03_05_02 p.83 says so
        // for an unsupported erase code, and a negative confirmation announces the
        // process time 0000h (p.81). Before, the device answered "unsupported erase
        // code" and rebooted all the same. (upstream f905746)
        if (errorCode != 0)
            return;

        doMasterReset(eraseCode, channel);
    }
    else
    {
        // Cannot happen as restartType is just one bit
        println("Unhandled restart type.");
        _platform.fatalError();
    }

    // Not restarted here: the T_ACK of the request (TransportLayer::A2 queues it ahead
    // of this indication) and, on a master reset, the A_Restart_Response are only
    // queued so far. Restarting at once dropped them, so the tool never learnt that
    // the device had taken the request. processPendingRestart() restarts from loop()
    // kRestartDeferMs on; a repeat meanwhile does not push it further out.
    // (upstream cd26481)
    if (_restartAt == 0)
    {
        _restartAt = millis();
        if (_restartAt == 0)
            _restartAt = 1;   // 0 means none pending
    }
}

void BauSystemB::processPendingRestart()
{
    if (_restartAt == 0 || millis() - _restartAt < kRestartDeferMs)
        return;
    _restartAt = 0;
    println("Restart (A_Restart)");
    // Flush the EEPROM before resetting
    _memory.writeMemory();
    _platform.restart();
}

void BauSystemB::basicRestartSoon()
{
    _basicRestartAt = millis();
    if (_basicRestartAt == 0)
        _basicRestartAt = 1;   // 0 means none pending
}

void BauSystemB::authorizeIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint32_t key)
{
    applicationLayer().authorizeResponse(AckRequested, priority, hopType, asap, secCtrl, 0);
}

void BauSystemB::userMemoryReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint32_t memoryAddress)
{
    uint8_t* p = _memory.toAbsoluteChecked(memoryAddress, number);
    if (p == nullptr) number = 0; // OOB read guard: keep the response within NVM
    applicationLayer().userMemoryReadResponse(AckRequested, priority, hopType, asap, secCtrl, number, memoryAddress, p);
}

void BauSystemB::userMemoryWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t number, uint32_t memoryAddress, uint8_t* data)
{
    _memory.writeMemory(memoryAddress, number, data);

    if (_deviceObj.verifyMode())
        userMemoryReadIndication(priority, hopType, asap, secCtrl, number, memoryAddress);
}

void BauSystemB::propertyDescriptionReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t objectIndex,
    uint8_t propertyId, uint8_t propertyIndex)
{
    uint8_t pid = propertyId;
    bool writeEnable = false;
    uint8_t type = 0;
    uint16_t numberOfElements = 0;
    uint8_t access = 0;
    InterfaceObject* obj = getInterfaceObject(objectIndex);
    if (obj)
        obj->readPropertyDescription(pid, propertyIndex, writeEnable, type, numberOfElements, access);

    applicationLayer().propertyDescriptionReadResponse(AckRequested, priority, hopType, asap, secCtrl, objectIndex, pid, propertyIndex,
        writeEnable, type, numberOfElements, access);
}

void BauSystemB::propertyExtDescriptionReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl,
    uint16_t objectType, uint16_t objectInstance, uint16_t propertyId, uint8_t descriptionType, uint16_t propertyIndex)
{
    uint8_t pid = propertyId;
    uint8_t pidx = propertyIndex;
    if(propertyId > 0xFF || propertyIndex > 0xFF)
    {
        println("BauSystemB::propertyExtDescriptionReadIndication: propertyId or Idx > 256 are not supported");
        return;
    }
    if(descriptionType != 0)
    {
        println("BauSystemB::propertyExtDescriptionReadIndication: only descriptionType 0 supported");
        return;
    }
    bool writeEnable = false;
    uint8_t type = 0;
    uint16_t numberOfElements = 0;
    uint8_t access = 0;
    InterfaceObject* obj = getInterfaceObject((ObjectType)objectType, objectInstance);
    if (obj)
        obj->readPropertyDescription(pid, pidx, writeEnable, type, numberOfElements, access);

    // Return the RESOLVED pid/index (readPropertyDescription resolves them in place, like the non-ext handler):
    // echoing the client's propertyId/propertyIndex made by-index reads report pid=0 -> ETS could not enumerate PIDs.
    applicationLayer().propertyExtDescriptionReadResponse(AckRequested, priority, hopType, asap, secCtrl, objectType, objectInstance, pid, pidx,
        descriptionType, writeEnable, type, numberOfElements, access);
}

void BauSystemB::propertyValueWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t objectIndex,
    uint8_t propertyId, uint8_t numberOfElements, uint16_t startIndex, uint8_t* data, uint8_t length)
{
    bool written = false;
    InterfaceObject* obj = getInterfaceObject(objectIndex);
    if(obj)
    {
        // Memory-safety guard (see propertyValueExtWriteIndication): numberOfElements is attacker-controlled and
        // DataProperty::write() memcpy()s numberOfElements*ElementSize() from `data`; never read past the payload.
        Property* prop = obj->property((PropertyID)propertyId);
        // PID_LOAD_STATE_CONTROL (PDT_CONTROL, ElementSize reports 1) reaches additionalLoadControls, which reads
        // 8 octets for LE_ADDITIONAL_LOAD_CONTROLS; ElementSize does not bound that -> drop a short/corrupt one.
        bool loadCtrlShort = (propertyId == PID_LOAD_STATE_CONTROL && length >= 1
                              && data[0] == LE_ADDITIONAL_LOAD_CONTROLS && length < 8);
        // Enforce the write-enable flag that A_PropertyDescription_Response reports:
        // without it a read-only property (serial number, version, manufacturer ID) was
        // writable from the bus and from any tunnel. Not inside writeProperty(), which
        // the stack also uses to initialise read-only properties.
        if (!loadCtrlShort && (prop == nullptr || (prop->WriteEnable() && (uint32_t)numberOfElements * prop->ElementSize() <= length)))
        {
            // numberOfElements is in/out: writeProperty() sets it to what the property
            // accepted, 0 on refusal.
            obj->writeProperty((PropertyID)propertyId, startIndex, data, numberOfElements);
            written = (numberOfElements != 0);
            if (written)
                _memory.scheduleSave();
        }
    }
    // A refused write is answered with zero elements and no data, instead of the old
    // value read back with the requested count, which reported the write as done.
    propertyValueReadIndication(priority, hopType, asap, secCtrl, objectIndex, propertyId, written ? numberOfElements : 0, startIndex);
}

void BauSystemB::propertyValueExtWriteIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, ObjectType objectType, uint8_t objectInstance,
    uint8_t propertyId, uint8_t numberOfElements, uint16_t startIndex, uint8_t* data, uint8_t length, bool confirmed)
{
    uint8_t returnCode = ReturnCodes::Success;

    InterfaceObject* obj = getInterfaceObject(objectType, objectInstance);
    if(obj)
    {
        // Memory-safety: numberOfElements is attacker-controlled; DataProperty::write() clamps it only against
        // _maxElements and then memcpy()s numberOfElements*ElementSize() from `data`, over-reading the
        // `length`-octet payload (and persisting the stolen bytes into the property). Reject a write that
        // claims more element data than the payload carries.
        Property* prop = obj->property((PropertyID)propertyId);
        // see propertyValueWriteIndication: the LE_ADDITIONAL_LOAD_CONTROLS callback reads 8 octets (PDT_CONTROL
        // ElementSize reports 1 and does not bound it) -> reject a short/corrupt load-control write.
        bool loadCtrlShort = (propertyId == PID_LOAD_STATE_CONTROL && length >= 1
                              && data[0] == LE_ADDITIONAL_LOAD_CONTROLS && length < 8);
        if (loadCtrlShort || (prop != nullptr && (uint32_t)numberOfElements * prop->ElementSize() > length))
            returnCode = ReturnCodes::DataOverflow;
        else if (prop != nullptr && !prop->WriteEnable())  // see propertyValueWriteIndication
            returnCode = ReturnCodes::AccessReadOnly;
        else
        {
            obj->writeProperty((PropertyID)propertyId, startIndex, data, numberOfElements);
            if (numberOfElements != 0)
                _memory.scheduleSave();
        }
    }
    else
        returnCode = ReturnCodes::AddressVoid;

    if (confirmed)
    {
        applicationLayer().propertyValueExtWriteConResponse(AckRequested, priority, hopType, asap, secCtrl, objectType, objectInstance, propertyId, numberOfElements, startIndex, returnCode);
    }
}

void BauSystemB::propertyValueReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t objectIndex,
    uint8_t propertyId, uint8_t numberOfElements, uint16_t startIndex)
{
    uint8_t size = 0;
    uint8_t elementCount = numberOfElements;
#ifdef LOG_KNX_PROP
    print("propertyValueReadIndication: ObjIdx ");
    print(objectIndex);
    print(" propId ");
    print(propertyId);
    print(" num ");
    print(numberOfElements);
    print(" start ");
    print(startIndex);
#endif

    InterfaceObject* obj = getInterfaceObject(objectIndex);
    if (obj)
    {
        uint8_t elementSize = obj->propertySize((PropertyID)propertyId);
        if (startIndex > 0)
        {
            // EC: clamp count so elementSize*count fits the uint8 buffer -> no size truncation mismatch and no
            // oversized stack VLA (a PropertyValueRead with a large count would otherwise overflow data[]).
            uint16_t total = (uint16_t)elementSize * numberOfElements;
            if (total > 255)
            {
                elementCount = elementSize ? (uint8_t)(255 / elementSize) : 0;
                total = (uint16_t)elementSize * elementCount;
            }
            size = (uint8_t)total;
        }
        else
            size = sizeof(uint16_t); // size of property array entry 0 which contains the current number of elements
    }
    else
        elementCount = 0;

    uint8_t data[size];
    if(obj)
        obj->readProperty((PropertyID)propertyId, startIndex, elementCount, data);

    if (elementCount == 0)
        size = 0;
    
    applicationLayer().propertyValueReadResponse(AckRequested, priority, hopType, asap, secCtrl, objectIndex, propertyId, elementCount,
                                        startIndex, data, size);
}

void BauSystemB::propertyValueExtReadIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, ObjectType objectType, uint8_t objectInstance,
    uint8_t propertyId, uint8_t numberOfElements, uint16_t startIndex)
{
    uint8_t size = 0;
    uint8_t elementCount = numberOfElements;
    InterfaceObject* obj = getInterfaceObject(objectType, objectInstance);
    if (obj)
    {
        uint8_t elementSize = obj->propertySize((PropertyID)propertyId);
        if (startIndex > 0)
        {
            // EC: clamp count so elementSize*count fits the uint8 buffer -> no size truncation mismatch and no
            // oversized stack VLA (a PropertyValueExtRead with numberOfElements up to 255 over the tunnel would
            // otherwise overflow data[]).
            uint16_t total = (uint16_t)elementSize * numberOfElements;
            if (total > 255)
            {
                elementCount = elementSize ? (uint8_t)(255 / elementSize) : 0;
                total = (uint16_t)elementSize * elementCount;
            }
            size = (uint8_t)total;
        }
        else
            size = sizeof(uint16_t); // size of propert array entry 0 which is the size
    }
    else
        elementCount = 0;

    uint8_t data[size];
    if(obj)
        obj->readProperty((PropertyID)propertyId, startIndex, elementCount, data);

    if (elementCount == 0)
        size = 0;

    applicationLayer().propertyValueExtReadResponse(AckRequested, priority, hopType, asap, secCtrl, objectType, objectInstance, propertyId, elementCount,
                                           startIndex, data, size);
}

void BauSystemB::functionPropertyCommandIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t objectIndex,
                                                   uint8_t propertyId, uint8_t* data, uint8_t length)
{
    uint8_t resultData[kFunctionPropertyResultBufferMaxSize];
    uint8_t resultLength = sizeof(resultData); // tell the callee the maximum size of the buffer

    bool handled = false;

    InterfaceObject* obj = getInterfaceObject(objectIndex);
    if(obj)
    {
        Property* prop = obj->property((PropertyID)propertyId);
        if (prop != nullptr && prop->Type() == PDT_FUNCTION) // property() returns nullptr for an unknown PID -> null-deref
        {
            obj->command((PropertyID)propertyId, data, length, resultData, resultLength);
            handled = true;
        }
        else
        {
            if(_functionProperty != 0)
                if(_functionProperty(objectIndex, propertyId, length, data, resultData, resultLength))
                    handled = true;

            if (!handled && prop != nullptr)
            {
                // 03_03_07 §3.4.7.3: a property that exists but is not
                // PDT_FUNCTION is answered with a response carrying neither
                // return code nor data. Staying silent would leave the caller
                // in a layer-4 timeout instead.
                resultLength = 0;
                handled = true;
            }
        }
    } else {
        if(_functionProperty != 0)
            if(_functionProperty(objectIndex, propertyId, length, data, resultData, resultLength))
                handled = true;
    }

    //only return a value it was handled by a property or function
    if(handled)
        applicationLayer().functionPropertyStateResponse(AckRequested, priority, hopType, asap, secCtrl, objectIndex, propertyId, resultData, resultLength);
}

void BauSystemB::functionPropertyStateIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, uint8_t objectIndex,
                                                 uint8_t propertyId, uint8_t* data, uint8_t length)
{
    uint8_t resultData[kFunctionPropertyResultBufferMaxSize];
    uint8_t resultLength = sizeof(resultData); // tell the callee the maximum size of the buffer

    // Start out unhandled, as the command twin above does. Initialised to true,
    // an A_FunctionPropertyState_Read for a property that exists but is not
    // PDT_FUNCTION fell through to the response below with resultLength still at
    // the buffer size (255) and resultData uninitialised, because this device
    // registers no _functionPropertyState callback.
    bool handled = false;

    InterfaceObject* obj = getInterfaceObject(objectIndex);
    if(obj)
    {
        Property* prop = obj->property((PropertyID)propertyId);
        if (prop != nullptr && prop->Type() == PDT_FUNCTION) // property() returns nullptr for an unknown PID -> null-deref
        {
            obj->state((PropertyID)propertyId, data, length, resultData, resultLength);
            handled = true;
        }
        else
        {
            if(_functionPropertyState != 0)
                if(_functionPropertyState(objectIndex, propertyId, length, data, resultData, resultLength))
                    handled = true;

            if (!handled && prop != nullptr)
            {
                // 03_03_07 §3.4.7.3, same rule as for the command twin: answer
                // without return code and without data.
                resultLength = 0;
                handled = true;
            }
        }
    } else {
        if(_functionPropertyState != 0)
            if(_functionPropertyState(objectIndex, propertyId, length, data, resultData, resultLength))
                handled = true;
    }

    //only return a value it was handled by a property or function
    if(handled)
        applicationLayer().functionPropertyStateResponse(AckRequested, priority, hopType, asap, secCtrl, objectIndex, propertyId, resultData, resultLength);
}

void BauSystemB::functionPropertyExtCommandIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, ObjectType objectType, uint8_t objectInstance,
                                                      uint8_t propertyId, uint8_t* data, uint8_t length)
{
    if (length == 0) return; // the reserved input octet data[0] must be present; drop a truncated ext function-property command
    uint8_t resultData[kFunctionPropertyResultBufferMaxSize];
    uint8_t resultLength = 1; // we always have to include the return code at least

    InterfaceObject* obj = getInterfaceObject(objectType, objectInstance);
    if(obj)
    {
        Property* prop = obj->property((PropertyID)propertyId);
        PropertyDataType propType = prop != nullptr ? prop->Type() : (PropertyDataType)0; // null (unknown PID) -> non-FUNCTION sentinel, never deref null

        if (propType == PDT_FUNCTION)
        {
            // The first byte is reserved and 0 for PDT_FUNCTION
            uint8_t reservedByte = data[0];
            if (reservedByte != 0x00)
            {
                resultData[0] = ReturnCodes::DataVoid;
            }
            else
            {
                resultLength = sizeof(resultData); // tell the callee the maximum size of the buffer
                obj->command((PropertyID)propertyId, data, length, resultData, resultLength);
                // resultLength was modified by the callee
            }
        }
        else if (propType == PDT_CONTROL)
        {
            uint8_t count = 1;
            // guard: LE_ADDITIONAL_LOAD_CONTROLS reads 8 octets (see propertyValueWriteIndication); skip a short/corrupt one
            if (propertyId == PID_LOAD_STATE_CONTROL && length >= 1 && data[0] == LE_ADDITIONAL_LOAD_CONTROLS && length < 8)
                count = 0;
            else
                obj->writeProperty((PropertyID)propertyId, 1, data, count);
            if (count == 1)
            {
                // Read the current state (one byte only) for the response
                obj->readProperty((PropertyID)propertyId, 1, count, &resultData[1]);
                resultLength = count ? 2 : 1;
                resultData[0] = count ? ReturnCodes::Success : ReturnCodes::DataVoid;
            }
            else
            {
                resultData[0] = ReturnCodes::AddressVoid;
            }
        }
        else
        {
            resultData[0] = ReturnCodes::DataTypeConflict;
        }
    }
    else
    {
        resultData[0] = ReturnCodes::GenericError;
    }

    applicationLayer().functionPropertyExtStateResponse(AckRequested, priority, hopType, asap, secCtrl, objectType, objectInstance, propertyId, resultData, resultLength);
}

void BauSystemB::functionPropertyExtStateIndication(Priority priority, HopCountType hopType, uint16_t asap, const SecurityControl &secCtrl, ObjectType objectType, uint8_t objectInstance,
                                                    uint8_t propertyId, uint8_t* data, uint8_t length)
{
    if (length == 0) return; // the reserved input octet data[0] must be present; drop a truncated ext function-property state read
    uint8_t resultData[kFunctionPropertyResultBufferMaxSize];
    // Return code only, like the ext command twin. The error paths below write
    // just resultData[0]; with the buffer size here, the response carried 254
    // further octets of uninitialised stack onto the bus. 03_03_07 §3.4.8.3:
    // the returned PDU shall not contain the data field. The PDT_FUNCTION and
    // PDT_CONTROL branches set the length they actually produce.
    uint8_t resultLength = 1;

    InterfaceObject* obj = getInterfaceObject(objectType, objectInstance);
    if(obj)
    {
        Property* prop = obj->property((PropertyID)propertyId);
        PropertyDataType propType = prop != nullptr ? prop->Type() : (PropertyDataType)0; // null (unknown PID) -> non-FUNCTION sentinel, never deref null

        if (propType == PDT_FUNCTION)
        {
            // The first byte is reserved and 0 for PDT_FUNCTION
            uint8_t reservedByte = data[0];
            if (reservedByte != 0x00)
            {
                resultData[0] = ReturnCodes::DataVoid;
            }
            else
            {
                resultLength = sizeof(resultData); // tell the callee the maximum size of the buffer
                obj->state((PropertyID)propertyId, data, length, resultData, resultLength);
                // resultLength was modified by the callee
            }
        }
        else if (propType == PDT_CONTROL)
        {
            uint8_t count = 1;
            // Read the current state (one byte only) for the response
            obj->readProperty((PropertyID)propertyId, 1, count, &resultData[1]);
            resultLength = count ? 2 : 1;
            resultData[0] = count ? ReturnCodes::Success : ReturnCodes::DataVoid;
        }
        else
        {
            resultData[0] = ReturnCodes::DataTypeConflict;
        }
    }
    else
    {
        resultData[0] = ReturnCodes::GenericError;
    }

    applicationLayer().functionPropertyExtStateResponse(AckRequested, priority, hopType, asap, secCtrl, objectType, objectInstance, propertyId, resultData, resultLength);
}

void BauSystemB::individualAddressReadIndication(HopCountType hopType, const SecurityControl &secCtrl)
{
    if (_deviceObj.progMode())
        applicationLayer().individualAddressReadResponse(AckRequested, hopType, secCtrl);
}

void BauSystemB::individualAddressWriteIndication(HopCountType hopType, const SecurityControl &secCtrl, uint16_t newaddress)
{
    if (_deviceObj.progMode())
    {
        _deviceObj.individualAddress(newaddress);
        _memory.scheduleSave();
    }
}

void BauSystemB::individualAddressSerialNumberWriteIndication(Priority priority, HopCountType hopType, const SecurityControl &secCtrl, uint16_t newIndividualAddress,
                                                          uint8_t* knxSerialNumber)
{
    // If the received serial number matches our serial number
    // then store the received new individual address in the device object
    if (!memcmp(knxSerialNumber, _deviceObj.propertyData(PID_SERIAL_NUMBER), 6))
    {
        _deviceObj.individualAddress(newIndividualAddress);
        _memory.scheduleSave();
    }
}

void BauSystemB::individualAddressSerialNumberReadIndication(Priority priority, HopCountType hopType, const SecurityControl &secCtrl, uint8_t* knxSerialNumber)
{
    // If the received serial number matches our serial number
    // then send a response with the serial number. The domain address is set to 0 for closed media.
    // An open medium BAU has to override this method and provide a proper domain address.
    if (!memcmp(knxSerialNumber, _deviceObj.propertyData(PID_SERIAL_NUMBER), 6))
    {
        uint8_t emptyDomainAddress[2] = {0x00};
        applicationLayer().IndividualAddressSerialNumberReadResponse(priority, hopType, secCtrl, emptyDomainAddress, knxSerialNumber);
    }
}

void BauSystemB::addSaveRestore(SaveRestore* obj)
{
    _memory.addSaveRestore(obj);
}

bool BauSystemB::restartRequest(uint16_t asap, const SecurityControl secCtrl)
{
    if (applicationLayer().isConnected())
        return false;
    _restartState = Connecting; // order important, has to be set BEFORE connectRequest
    _restartSecurity = secCtrl;
    applicationLayer().connectRequest(asap, SystemPriority);
    if (_restartState == Idle)
        return false; // refused at once: E25 while another T_Connect waits, or a synchronous negative con (E20)
    applicationLayer().deviceDescriptorReadRequest(AckRequested, SystemPriority, NetworkLayerParameter, asap, secCtrl, 0);
    return true;
}

// The transport connection closed (T_Disconnect.ind of A5/A6, or .con of A14/A15, 03_03_04): a pending restartRequest() stops.
void BauSystemB::connectionClosed(uint16_t tsap)
{
    _restartState = Idle;
    _deviceObj.verifyMode(false); // 03_05_01 4.2.14.7.3 p.36: disabled when the connection closes
}

void BauSystemB::connectConfirm(uint16_t tsap)
{
    if (_restartState == Connecting)
    {
        /* restart connection is confirmed, go to the next state */
        _restartState = Connected;
        _restartDelay = millis();
    }
    else
    {
        _restartState = Idle;
    }
}

void BauSystemB::nextRestartState()
{
    switch (_restartState)
    {
        case Idle:
            /* inactive state, do nothing */
            break;
        case Connecting:
            /* wait for connection, we do nothing here */
            break;
        case Connected:
            /* connection confirmed, we send restartRequest, but we wait a moment (sending ACK etc)... */
            if (millis() - _restartDelay > 30)
            {
                applicationLayer().restartRequest(AckRequested, SystemPriority, NetworkLayerParameter, _restartSecurity);
                _restartState = Restarted;
                _restartDelay = millis();
            }
            break;
        case Restarted:
            /* restart is finished, we send a disconnect */
            if (millis() - _restartDelay > 30)
            {
                applicationLayer().disconnectRequest(SystemPriority);
                _restartState = Idle;
            }
        default:
            break;
    }
}

void BauSystemB::deferNetworkParameterResponse(bool system, Priority priority, HopCountType hopType, const SecurityControl& secCtrl,
                                               uint16_t objectType, uint16_t propertyId, const uint8_t* testInfo, uint16_t testInfoLength,
                                               uint32_t maxWaitMs)
{
    PendingNetworkParameterResponse& r = _networkParameterResponse[system ? 1 : 0];
    if (r.pending || testInfoLength > sizeof(r.testInfo))
        return;
    r.dueAt = millis() + (uint32_t)random(0, (long)maxWaitMs + 1);
    r.priority = priority;
    r.hopType = hopType;
    r.secCtrl = secCtrl;
    r.objectType = objectType;
    r.propertyId = propertyId;
    memcpy(r.testInfo, testInfo, testInfoLength);
    r.testInfoLength = (uint8_t)testInfoLength;
    r.pending = true;
}

void BauSystemB::loopNetworkParameterResponse()
{
    const uint32_t now = millis();
    for (uint8_t i = 0; i < 2; i++)
    {
        PendingNetworkParameterResponse& r = _networkParameterResponse[i];
        if (!r.pending || (int32_t)(now - r.dueAt) < 0)
            continue;
        r.pending = false;
        if (!_deviceObj.progMode())
            continue;
        const uint8_t* serialNumber = _deviceObj.propertyData(PID_SERIAL_NUMBER);
        if (i == 1)
            applicationLayer().systemNetworkParameterReadResponse(r.priority, r.hopType, r.secCtrl, r.objectType, r.propertyId,
                                                                  r.testInfo, r.testInfoLength, (uint8_t*)serialNumber, 6);
        else
            applicationLayer().networkParameterReadResponse(r.priority, r.hopType, r.secCtrl, r.objectType, (uint8_t)r.propertyId,
                                                            r.testInfo, r.testInfoLength, serialNumber, 6);
    }
}

void BauSystemB::systemNetworkParameterReadIndication(Priority priority, HopCountType hopType, const SecurityControl &secCtrl, uint16_t objectType,
                                                      uint16_t propertyId, uint8_t* testInfo, uint16_t testInfoLength)
{
    uint8_t operand;

    popByte(operand, testInfo + 1); // First byte (+ 0) contains only 4 reserved bits (0)

    // See KNX spec. 3.5.2 p.33 (Management Procedures: Procedures with A_SystemNetworkParameter_Read)
    switch((NmReadSerialNumberType)operand)
    {
        case NM_Read_SerialNumber_By_ProgrammingMode: // NM_Read_SerialNumber_By_ProgrammingMode
            // Only send a reply if programming mode is on
            if (_deviceObj.progMode() && (objectType == OT_DEVICE) && (propertyId == PID_SERIAL_NUMBER))
            {
                // The serial number, after a random wait of 0 to 1 s (03_05_02 2.20.1.4).
                // It went out at once.
                deferNetworkParameterResponse(true, priority, hopType, secCtrl, objectType, propertyId, testInfo, testInfoLength, 1000);
            }
        break;

        case NM_Read_SerialNumber_By_ExFactoryState: // NM_Read_SerialNumber_By_ExFactoryState
        break;

        case NM_Read_SerialNumber_By_PowerReset: // NM_Read_SerialNumber_By_PowerReset
        break;

        case NM_Read_SerialNumber_By_ManufacturerSpecific: // Manufacturer specific use of A_SystemNetworkParameter_Read
        break;
    }
}

void BauSystemB::systemNetworkParameterReadLocalConfirm(Priority priority, HopCountType hopType, const SecurityControl &secCtrl, uint16_t objectType,
                                                         uint16_t propertyId, uint8_t* testInfo, uint16_t testInfoLength, bool status)
{
}

void BauSystemB::propertyValueRead(ObjectType objectType, uint8_t objectInstance, uint8_t propertyId,
                                   uint8_t &numberOfElements, uint16_t startIndex,
                                   uint8_t **data, uint32_t &length)
{
    uint32_t size = 0;
    uint8_t elementCount = numberOfElements;

    InterfaceObject* obj = getInterfaceObject(objectType, objectInstance);

    if (obj)
    {
        uint8_t elementSize = obj->propertySize((PropertyID)propertyId);
        if (startIndex > 0)
            size = elementSize * numberOfElements;
        else
            size = sizeof(uint16_t); // size of property array entry 0 which contains the current number of elements
        *data = new uint8_t [size];
        obj->readProperty((PropertyID)propertyId, startIndex, elementCount, *data);
    }
    else
    {
        elementCount = 0;
        *data = nullptr;
    }

    numberOfElements = elementCount;
    length = size;
}

void BauSystemB::propertyValueWrite(ObjectType objectType, uint8_t objectInstance, uint8_t propertyId,
                                    uint8_t &numberOfElements, uint16_t startIndex,
                                    uint8_t* data, uint32_t length)
{
    InterfaceObject* obj =  getInterfaceObject(objectType, objectInstance);
    if(obj)
    {
        // Memory-safety (same class as propertyValue(Ext)WriteIndication, but this is the cEMI-server feeder):
        // the length is passed but DataProperty::write() clamps count only against _maxElements and then
        // memcpy()s numberOfElements*ElementSize() from `data`. Reject a write claiming more element data than
        // the `length`-octet payload carries -> no over-read past the cEMI request buffer, no info-leak persisted.
        Property* prop = obj->property((PropertyID)propertyId);
        // see propertyValueWriteIndication: bound the LE_ADDITIONAL_LOAD_CONTROLS 8-octet read against the payload
        bool loadCtrlShort = (propertyId == PID_LOAD_STATE_CONTROL && length >= 1
                              && data[0] == LE_ADDITIONAL_LOAD_CONTROLS && length < 8);
        if (loadCtrlShort || (prop != nullptr && (uint32_t)numberOfElements * prop->ElementSize() > length))
            numberOfElements = 0;
        else
        {
            obj->writeProperty((PropertyID)propertyId, startIndex, data, numberOfElements);
            // Only a write-enabled property is stored. cEMI clients write the
            // read-only PID_COMM_MODE on every connection; that must not cost a
            // flash write each time.
            if (numberOfElements != 0 && prop != nullptr && prop->WriteEnable())
                _memory.scheduleSave();
        }
    }
    else
        numberOfElements = 0;
}

Memory& BauSystemB::memory()
{
    return _memory;
}

void BauSystemB::versionCheckCallback(VersionCheckCallback func)
{
    _memory.versionCheckCallback(func);
}

VersionCheckCallback BauSystemB::versionCheckCallback()
{
    return _memory.versionCheckCallback();
}

void BauSystemB::beforeRestartCallback(BeforeRestartCallback func)
{
    _beforeRestart = func;
}

BeforeRestartCallback BauSystemB::beforeRestartCallback()
{
    return _beforeRestart;
}

void BauSystemB::functionPropertyCallback(FunctionPropertyCallback func)
{
    _functionProperty = func;
}

FunctionPropertyCallback BauSystemB::functionPropertyCallback()
{
    return _functionProperty;
}
void BauSystemB::functionPropertyStateCallback(FunctionPropertyCallback func)
{
    _functionPropertyState = func;
}

FunctionPropertyCallback BauSystemB::functionPropertyStateCallback()
{
    return _functionPropertyState;
}
