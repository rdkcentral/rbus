/*
 * If not stated otherwise in this file or this component's Licenses.txt file
 * the following copyright and licenses apply:
 *
 * Copyright 2016 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
*/

/*
 * Regression tests for _get_recursive_wildcard_handler_internal(), reached through the
 * exported get_recursive_wildcard_handler(): NULL handle, NULL pCount, empty parameter
 * name and "*" (stack buffer underflow of instanceName[length] / instanceName[length - 1]),
 * plus valid queries whose results must stay unchanged.
 */
#include <string>
#include <rbus.h>
#include "gtest/gtest.h"

extern "C" rbusError_t get_recursive_wildcard_handler(rbusHandle_t handle, char const *parameterName, const char* pRequestingComp, rbusProperty_t properties, int *pCount);

#define WC_NAME   "Device.WcTest.Name"
#define WC_TABLE  "Device.WcTest.Tbl."
#define WC_VAL    "Device.WcTest.Tbl.{i}.Val"

static rbusError_t wcNameGetHandler(rbusHandle_t handle, rbusProperty_t property, rbusGetHandlerOptions_t* opts)
{
    (void)handle; (void)opts;
    rbusValue_t value;
    rbusValue_Init(&value);
    rbusValue_SetString(value, "wcName");
    rbusProperty_SetValue(property, value);
    rbusValue_Release(value);
    return RBUS_ERROR_SUCCESS;
}

static rbusError_t wcValGetHandler(rbusHandle_t handle, rbusProperty_t property, rbusGetHandlerOptions_t* opts)
{
    (void)handle; (void)opts;
    /* the instance number is the last-but-one token of the requested name: Device.WcTest.Tbl.<n>.Val */
    std::string name = rbusProperty_GetName(property);
    size_t end = name.rfind('.');
    size_t start = name.rfind('.', end - 1);
    int inst = atoi(name.substr(start + 1, end - start - 1).c_str());
    rbusValue_t value;
    rbusValue_Init(&value);
    rbusValue_SetInt32(value, 100 + inst);
    rbusProperty_SetValue(property, value);
    rbusValue_Release(value);
    return RBUS_ERROR_SUCCESS;
}

class rbusGetRecursiveWildcardTest : public ::testing::Test
{
protected:
    rbusHandle_t handle;
    rbusProperty_t props;

    void SetUp() override
    {
        handle = NULL;
        props = NULL;
        ASSERT_EQ(rbus_open(&handle, "wcGetTest"), RBUS_ERROR_SUCCESS);

        rbusDataElement_t elems[3] = {
            {(char*)WC_NAME,  RBUS_ELEMENT_TYPE_PROPERTY, {wcNameGetHandler, NULL, NULL, NULL, NULL, NULL}},
            {(char*)WC_TABLE, RBUS_ELEMENT_TYPE_TABLE,    {NULL, NULL, NULL, NULL, NULL, NULL}},
            {(char*)WC_VAL,   RBUS_ELEMENT_TYPE_PROPERTY, {wcValGetHandler, NULL, NULL, NULL, NULL, NULL}}
        };
        ASSERT_EQ(rbus_regDataElements(handle, 3, elems), RBUS_ERROR_SUCCESS);
        ASSERT_EQ(rbusTable_registerRow(handle, WC_TABLE, 1, NULL), RBUS_ERROR_SUCCESS);
        ASSERT_EQ(rbusTable_registerRow(handle, WC_TABLE, 2, NULL), RBUS_ERROR_SUCCESS);
        rbusProperty_Init(&props, "result", NULL);
    }

    void TearDown() override
    {
        rbusProperty_Release(props);
        rbus_close(handle);
    }

    /* number of properties appended after the head node */
    int appended()
    {
        int n = 0;
        for (rbusProperty_t p = rbusProperty_GetNext(props); p; p = rbusProperty_GetNext(p))
            n++;
        return n;
    }

    rbusValue_t valueOf(const char* name)
    {
        for (rbusProperty_t p = rbusProperty_GetNext(props); p; p = rbusProperty_GetNext(p))
            if (std::string(rbusProperty_GetName(p)) == name)
                return rbusProperty_GetValue(p);
        return NULL;
    }
};

TEST_F(rbusGetRecursiveWildcardTest, NullHandleRejected)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(NULL, WC_NAME, "wcGetTest", props, &count), RBUS_ERROR_INVALID_INPUT);
    EXPECT_EQ(count, 0);
    EXPECT_EQ(appended(), 0);
}

TEST_F(rbusGetRecursiveWildcardTest, NullCountRejected)
{
    /* a valid property: without the check the success path increments *pCount */
    EXPECT_EQ(get_recursive_wildcard_handler(handle, WC_NAME, "wcGetTest", props, NULL), RBUS_ERROR_INVALID_INPUT);
    EXPECT_EQ(appended(), 0);
}

TEST_F(rbusGetRecursiveWildcardTest, NullParameterNameRejected)
{
    int count = 0;
    /* reachable from _get_callback_handler: _is_wildcard_query(NULL) is true; snprintf("%s", NULL) is undefined */
    EXPECT_EQ(get_recursive_wildcard_handler(handle, NULL, "wcGetTest", props, &count), RBUS_ERROR_INVALID_INPUT);
    EXPECT_EQ(count, 0);
    EXPECT_EQ(appended(), 0);
}

TEST_F(rbusGetRecursiveWildcardTest, EmptyNameDoesNotUnderflow)
{
    int count = 0;
    /* length = strlen("") - 1 = -1: instanceName[-1] must not be read */
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "", "wcGetTest", props, &count), RBUS_ERROR_ELEMENT_DOES_NOT_EXIST);
    EXPECT_EQ(count, 0);
    EXPECT_EQ(appended(), 0);
}

TEST_F(rbusGetRecursiveWildcardTest, StarOnlyDoesNotUnderflow)
{
    int count = 0;
    /* length = 0: instanceName[length - 1] = instanceName[-1] must not be read */
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "*", "wcGetTest", props, &count), RBUS_ERROR_ELEMENT_DOES_NOT_EXIST);
    EXPECT_EQ(count, 0);
    EXPECT_EQ(appended(), 0);
}

TEST_F(rbusGetRecursiveWildcardTest, SinglePropertyUnchanged)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(handle, WC_NAME, "wcGetTest", props, &count), RBUS_ERROR_SUCCESS);
    EXPECT_EQ(count, 1);
    ASSERT_EQ(appended(), 1);
    rbusValue_t v = valueOf(WC_NAME);
    ASSERT_NE(v, nullptr);
    EXPECT_STREQ(rbusValue_GetString(v, NULL), "wcName");
}

TEST_F(rbusGetRecursiveWildcardTest, UnknownNameNotFound)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "Device.WcTest.Nope", "wcGetTest", props, &count), RBUS_ERROR_ELEMENT_DOES_NOT_EXIST);
    EXPECT_EQ(count, 0);
}

TEST_F(rbusGetRecursiveWildcardTest, PartialPathUnchanged)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "Device.WcTest.", "wcGetTest", props, &count), RBUS_ERROR_SUCCESS);
    /* Name + Val of the two rows */
    EXPECT_EQ(count, 3);
    EXPECT_EQ(appended(), 3);
    ASSERT_NE(valueOf("Device.WcTest.Tbl.1.Val"), nullptr);
    EXPECT_EQ(rbusValue_GetInt32(valueOf("Device.WcTest.Tbl.1.Val")), 101);
    ASSERT_NE(valueOf("Device.WcTest.Tbl.2.Val"), nullptr);
    EXPECT_EQ(rbusValue_GetInt32(valueOf("Device.WcTest.Tbl.2.Val")), 102);
}

TEST_F(rbusGetRecursiveWildcardTest, TrailingStarSameAsPartialPath)
{
    int count = 0;
    /* "Device.WcTest.*": the ".*" is stripped and the remaining "Device.WcTest." is a partial path */
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "Device.WcTest.*", "wcGetTest", props, &count), RBUS_ERROR_SUCCESS);
    EXPECT_EQ(count, 3);
    EXPECT_EQ(appended(), 3);
}

TEST_F(rbusGetRecursiveWildcardTest, RowWildcardUnchanged)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "Device.WcTest.Tbl.*.Val", "wcGetTest", props, &count), RBUS_ERROR_SUCCESS);
    EXPECT_EQ(count, 2);
    ASSERT_EQ(appended(), 2);
    ASSERT_NE(valueOf("Device.WcTest.Tbl.1.Val"), nullptr);
    EXPECT_EQ(rbusValue_GetInt32(valueOf("Device.WcTest.Tbl.1.Val")), 101);
    ASSERT_NE(valueOf("Device.WcTest.Tbl.2.Val"), nullptr);
    EXPECT_EQ(rbusValue_GetInt32(valueOf("Device.WcTest.Tbl.2.Val")), 102);
}

TEST_F(rbusGetRecursiveWildcardTest, WildcardOnNonTableRejected)
{
    int count = 0;
    EXPECT_EQ(get_recursive_wildcard_handler(handle, "Device.WcTest.*.Val", "wcGetTest", props, &count), RBUS_ERROR_ACCESS_NOT_ALLOWED);
    EXPECT_EQ(count, 0);
}
